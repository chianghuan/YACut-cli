// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "support/test_framework.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include "yacut/draft/draft_history.hpp"

namespace {

struct TempDir {
  std::filesystem::path dir;
  explicit TempDir(const char* prefix) {
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    dir = std::filesystem::temp_directory_path() /
          (std::string("yacut_hist_") + prefix + "_" + std::to_string(stamp));
    std::filesystem::create_directories(dir);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

void write_text(const std::filesystem::path& p, const std::string& content) {
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string read_text(const std::filesystem::path& p) {
  std::ifstream ifs(p, std::ios::binary);
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

std::string make_draft(const std::string& title_text, double x_offset = 0.0) {
  std::ostringstream oss;
  oss << R"({
  "version": 1,
  "canvas": { "width": 1280, "height": 720 },
  "assets": {
    "bg": { "path": "clip.bin" }
  },
  "tracks": [
    {
      "id": "v1",
      "kind": "video",
      "clips": [
        { "id": "t1", "type": "text", "text": ")"
      << title_text << R"(", "timeline": { "start": 0, "end": 2000 } }
      ]
    }
  ],
  "params": {
    "clips": {
      "v1/t1": { "x": )"
      << x_offset << R"( }
    }
  }
})";
  return oss.str();
}

}  // namespace

TEST(DraftHistory, DedupUndoRedoBranchTruncateAndEviction) {
  TempDir tmp("core");
  const auto draft_path = tmp.dir / "proj.json";
  const auto asset_path = tmp.dir / "clip.bin";
  write_text(asset_path, "initial-asset-bytes");

  const std::string v1 = make_draft("Hello V1", 0.0);
  const std::string v2 = make_draft("Hello V1", 0.15);
  const std::string v3 = make_draft("Hello V3", 0.25);
  write_text(draft_path, v1);

  using yacut::draft::DraftHistoryStore;
  const std::string dp = draft_path.generic_string();
  const std::string rr = tmp.dir.generic_string();

  // 1) Initial snapshot + SHA-256 dedup
  auto r1 = DraftHistoryStore::record_snapshot(dp, rr, "open", "初版");
  ASSERT_TRUE(r1.has_value());
  EXPECT_TRUE(r1.value().recorded);
  EXPECT_EQ(r1.value().rev, 1U);

  auto dup = DraftHistoryStore::record_snapshot(dp, rr, "manual", "重复");
  ASSERT_TRUE(dup.has_value());
  EXPECT_FALSE(dup.value().recorded);
  EXPECT_EQ(dup.value().rev, 1U);

  // 2) Record v2 (L1) and v3 (L2)
  write_text(draft_path, v2);
  auto r2 = DraftHistoryStore::record_snapshot(dp, rr, "update", "微调位置");
  ASSERT_TRUE(r2.has_value());
  EXPECT_TRUE(r2.value().recorded);
  EXPECT_EQ(r2.value().rev, 2U);

  write_text(draft_path, v3);
  auto r3 = DraftHistoryStore::record_snapshot(dp, rr, "manual", "改标题文案");
  ASSERT_TRUE(r3.has_value());
  EXPECT_TRUE(r3.value().recorded);
  EXPECT_EQ(r3.value().rev, 3U);

  // 3) Undo 1 step -> v2, Redo 1 step -> v3
  auto u1 = DraftHistoryStore::undo(dp, rr, 1U);
  ASSERT_TRUE(u1.has_value());
  EXPECT_EQ(u1.value().from_rev, 3U);
  EXPECT_EQ(u1.value().to_rev, 2U);
  EXPECT_FALSE(u1.value().auto_saved_external);
  EXPECT_TRUE(u1.value().drifted_assets.empty());
  EXPECT_EQ(read_text(draft_path), v2);

  auto rd1 = DraftHistoryStore::redo(dp, rr, 1U);
  ASSERT_TRUE(rd1.has_value());
  EXPECT_EQ(rd1.value().from_rev, 2U);
  EXPECT_EQ(rd1.value().to_rev, 3U);
  EXPECT_EQ(read_text(draft_path), v3);

  // 4) Undo to r2, then write new v4 -> truncates redo branch (r3 gone)
  ASSERT_TRUE(DraftHistoryStore::undo(dp, rr, 1U).has_value());
  const std::string v4 = make_draft("Hello V4", 0.35);
  write_text(draft_path, v4);
  auto r4 = DraftHistoryStore::record_snapshot(dp, rr, "manual", "新分支");
  ASSERT_TRUE(r4.has_value());
  EXPECT_EQ(r4.value().rev, 4U);

  auto lst = DraftHistoryStore::list(dp);
  ASSERT_TRUE(lst.has_value());
  EXPECT_EQ(lst.value().cursor, 4U);
  EXPECT_TRUE(lst.value().can_undo);
  EXPECT_FALSE(lst.value().can_redo);
  EXPECT_EQ(lst.value().entries.size(), 3U);  // r1, r2, r4

  // 5) Eviction when max_entries = 2
  const std::string v5 = make_draft("Hello V5", 0.45);
  write_text(draft_path, v5);
  auto r5 = DraftHistoryStore::record_snapshot(dp, rr, "manual", "裁剪旧版", /*max_entries=*/2U);
  ASSERT_TRUE(r5.has_value());
  auto lst2 = DraftHistoryStore::list(dp);
  ASSERT_TRUE(lst2.has_value());
  EXPECT_EQ(lst2.value().entries.size(), 2U);
  EXPECT_EQ(lst2.value().entries.front().rev, 4U);
  EXPECT_EQ(lst2.value().entries.back().rev, 5U);
}

TEST(DraftHistory, ExternalEditProtectionAndAssetDriftDetection) {
  TempDir tmp("drift");
  const auto draft_path = tmp.dir / "proj.json";
  const auto asset_path = tmp.dir / "clip.bin";
  write_text(asset_path, "original-bytes");

  const std::string v1 = make_draft("V1", 0.0);
  const std::string v2 = make_draft("V2", 0.1);
  write_text(draft_path, v1);

  using yacut::draft::DraftHistoryStore;
  const std::string dp = draft_path.generic_string();
  const std::string rr = tmp.dir.generic_string();

  ASSERT_TRUE(DraftHistoryStore::record_snapshot(dp, rr, "open", "初版").has_value());
  write_text(draft_path, v2);
  ASSERT_TRUE(DraftHistoryStore::record_snapshot(dp, rr, "manual", "二版").has_value());

  // User makes an uncommitted manual edit AND modifies external asset on disk.
  const std::string manual_edit = make_draft("User Manual Edit", 0.2);
  write_text(draft_path, manual_edit);
  write_text(asset_path, "modified-external-asset-with-different-size");

  // Undo should auto-save manual_edit as r3 ("external") first, then restore r2, AND flag clip.bin!
  auto u = DraftHistoryStore::undo(dp, rr, 1U);
  ASSERT_TRUE(u.has_value());
  EXPECT_TRUE(u.value().auto_saved_external);
  EXPECT_EQ(u.value().from_rev, 3U);
  EXPECT_EQ(u.value().to_rev, 2U);
  EXPECT_EQ(read_text(draft_path), v2);
  ASSERT_EQ(u.value().drifted_assets.size(), 1U);
  EXPECT_EQ(u.value().drifted_assets[0], "clip.bin");

  // Redo recovers the auto-saved manual_edit!
  auto rd = DraftHistoryStore::redo(dp, rr, 1U);
  ASSERT_TRUE(rd.has_value());
  EXPECT_EQ(read_text(draft_path), manual_edit);

  // Clear removes history directory cleanly.
  EXPECT_TRUE(DraftHistoryStore::clear(dp).ok());
  auto after_clear = DraftHistoryStore::list(dp);
  ASSERT_TRUE(after_clear.has_value());
  EXPECT_TRUE(after_clear.value().entries.empty());
}
