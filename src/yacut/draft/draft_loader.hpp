// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 草稿加载与翻译（design D7）。
//
// 不产生中间文档模型：解析过程中的素材/轨道/片段视图只在 draft_loader.cpp 的栈上
// 存在，立即翻译为运行时产物。本头不包含 JSON 库类型；nlohmann/json.hpp 只在
// draft_loader.cpp 这一个 TU 内出现。
//
// 宽容策略（design D6）：JSON 语法错误、缺少 canvas 或 tracks 返回错误且不产生
// 部分产物；单个素材/轨道/片段的语义异常被跳过或归一化，并随产物返回 warning。
// 素材打开失败不丢片段：片段以 offline 标记保留在时间线上，维持总时长与后续
// 片段位置，但不产生素材请求。

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/core/runtime/effect_params.hpp"
#include "yacut/core/timeline/timeline.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/draft/draft_path.hpp"

namespace yacut::draft {

using core::AssetId;
using core::ClipId;
using core::EffectParams;
using core::Expected;
using core::Timeline;
using core::TrackId;

enum class TrackKind { video, audio };

// 持久化的草稿字符串 ID -> 运行时整数 ID 映射表（单调递增发号，零碰撞、跨 load 稳定）。
// 约定：
// - assets 内 asset_id 全局唯一；
// - 同一序列层内 track_id 唯一；
// - 同一轨道内 clip_id 唯一（运行时键按 [scope]\0track_id\0clip_id 拼接，不同轨同名 clip 互不冲突）。
class DraftIdRegistry {
 public:
  AssetId intern_asset(std::string_view asset_id);
  TrackId intern_track(std::string_view scoped_track_key);
  ClipId intern_clip(std::string_view scoped_clip_key);

  std::optional<AssetId> find_asset(std::string_view asset_id) const;
  std::optional<TrackId> find_track(std::string_view scoped_track_key) const;
  std::optional<ClipId> find_clip(std::string_view scoped_clip_key) const;

  static std::string make_track_key(std::string_view scope, std::string_view track_id);
  static std::string make_clip_key(std::string_view scope, std::string_view track_id,
                                   std::string_view clip_id);

 private:
  std::unordered_map<std::string, AssetId> assets_;
  std::unordered_map<std::string, TrackId> tracks_;
  std::unordered_map<std::string, ClipId> clips_;
  AssetId next_asset_id_ = 1;
  TrackId next_track_id_ = 1;
  ClipId next_clip_id_ = 1;
};

// 一次加载的翻译产物，不是草稿文档模型。
struct LoadResult {
  Timeline timeline;
  // 草稿画布尺寸（像素）：播放合成固定按此尺寸出图。
  std::uint32_t canvas_width = 0;
  std::uint32_t canvas_height = 0;
  // 成功打开的素材：草稿 asset id -> AssetId。打开失败的素材不在表中，
  // 其片段以 Clip::offline 标记保留。
  std::unordered_map<std::string, AssetId> assets;
  // 成功打开的素材：AssetId -> 解析后的平台路径。
  std::unordered_map<AssetId, std::string> asset_paths;
  // 轨道 id 原值 -> 运行时 TrackId。
  std::unordered_map<std::string, TrackId> track_ids;
  std::unordered_map<TrackId, TrackKind> track_kinds;
  // tracks[] 原顺序，即界面回显顺序；下标即显示位置。
  std::vector<TrackId> track_order;
  EffectParams effect_params;
  // 非致命异常；不影响加载成功。
  std::vector<std::string> warnings;
};

// json 是完整草稿文本；paths 提供资源根与相对路径解析；opener 由宿主实现。
// id_registry 非空时跨多次 load 保持 AssetId / TrackId / ClipId 稳定；为空时使用本次临时表。
Expected<LoadResult> load_draft(std::string_view json, const PathResolver& paths,
                                AssetOpener& opener, DraftIdRegistry* id_registry = nullptr);

}  // namespace yacut::draft
