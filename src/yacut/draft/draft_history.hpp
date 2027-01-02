// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 草稿全量快照历史与 Undo/Redo 存储引擎（P1-10 最小基线，零 editor 依赖）：
// - 存储于 <draft_dir>/.yacut-history/<sanitized_stem>/（index.json + 不可变 rXXXX.json + .lock）；
// - 所有快照、索引与草稿回写均走原子临时文件替换（.part -> rename），绝不写坏主草稿；
// - 记录引用外部资产的文件指纹，Undo/Redo/Restore 时检测外部资产漂移并上报 drifted_assets；
// - Undo/Redo/Restore 前自动检测磁盘手工修改并补录 "external" 快照，确保零丢失。

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/export.hpp"

namespace yacut::draft {

struct AssetFingerprint {
  std::string rel_path;
  std::uint64_t size_bytes = 0;
  std::int64_t mtime_ns = 0;
  bool is_directory = false;
  bool exists = false;
};

struct DraftHistoryEntry {
  std::uint64_t rev = 0;
  std::string file;
  std::string ts;
  std::string sha256;
  std::string trigger;
  std::string change_level;
  std::string note;
  std::vector<AssetFingerprint> assets;
};

struct HistoryRecordResult {
  bool recorded = false;
  std::uint64_t rev = 0;
  std::string note;
  std::string sha256;
};

struct HistoryRestoreResult {
  std::uint64_t from_rev = 0;
  std::uint64_t to_rev = 0;
  std::string note;
  bool auto_saved_external = false;
  std::vector<std::string> drifted_assets;
};

struct HistoryListResult {
  std::uint64_t cursor = 0;
  std::size_t max_entries = 50U;
  bool can_undo = false;
  bool can_redo = false;
  std::vector<DraftHistoryEntry> entries;
};

class YACUT_API DraftHistoryStore final {
 public:
  static constexpr std::size_t kDefaultMaxEntries = 50U;

  // 返回草稿对应的历史目录路径：<draft_dir>/.yacut-history/<sanitized_stem>。
  static std::string history_dir_for(std::string_view draft_path);

  // 记录当前磁盘 draft_path 的全量快照；若与当前 cursor 哈希一致则跳过（recorded = false）。
  static core::Expected<HistoryRecordResult> record_snapshot(
      std::string_view draft_path, std::string_view resource_root = {},
      std::string_view trigger = "manual", std::string_view note = {},
      std::size_t max_entries = kDefaultMaxEntries);

  // 回退 steps 步（回退前自动保护磁盘外部手工修改）。
  static core::Expected<HistoryRestoreResult> undo(
      std::string_view draft_path, std::string_view resource_root = {},
      std::size_t steps = 1U);

  // 前进 steps 步。
  static core::Expected<HistoryRestoreResult> redo(
      std::string_view draft_path, std::string_view resource_root = {},
      std::size_t steps = 1U);

  // 恢复到指定修订号 target_rev（恢复前自动保护磁盘外部手工修改）。
  static core::Expected<HistoryRestoreResult> restore(
      std::string_view draft_path, std::string_view resource_root,
      std::uint64_t target_rev);

  // 列出历史条目与游标状态（无历史目录时返回空列表而非错误）。
  static core::Expected<HistoryListResult> list(
      std::string_view draft_path, std::size_t limit = kDefaultMaxEntries);

  // 清空该草稿的全部历史快照。
  static core::Status clear(std::string_view draft_path);
};

}  // namespace yacut::draft
