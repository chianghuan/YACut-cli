// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#include "yacut/draft/draft_history.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "yacut/core/platform/atomic_file.hpp"
#include "yacut/draft/draft_loader.hpp"
#include "yacut/draft/draft_path.hpp"

namespace yacut::draft {
namespace {

using core::ErrorCode;
using core::Expected;
using core::Status;
using nlohmann::json;
namespace fs = std::filesystem;

constexpr std::size_t kMaxNoteCodepoints = 24U;

std::string compute_sha256_hex(std::string_view data) {
  static constexpr std::array<std::uint32_t, 64> kK = {
      0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
      0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
      0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
      0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
      0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
      0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
      0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
      0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};
  auto rotr = [](std::uint32_t x, std::uint32_t n) noexcept { return (x >> n) | (x << (32U - n)); };
  std::array<std::uint32_t, 8> h = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                                    0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U};
  const std::uint64_t bit_len = static_cast<std::uint64_t>(data.size()) * 8ULL;
  const std::size_t pad_len = ((data.size() + 72U) / 64U) * 64U;
  std::vector<std::uint8_t> buf(pad_len, 0U);
  for (std::size_t i = 0U; i < data.size(); ++i) buf[i] = static_cast<std::uint8_t>(data[i]);
  buf[data.size()] = 0x80U;
  for (std::size_t i = 0U; i < 8U; ++i) buf[pad_len - 1U - i] = static_cast<std::uint8_t>((bit_len >> (i * 8U)) & 0xFFU);
  std::array<std::uint32_t, 64> w{};
  for (std::size_t off = 0U; off < pad_len; off += 64U) {
    for (std::size_t i = 0U; i < 16U; ++i)
      w[i] = (static_cast<std::uint32_t>(buf[off + i * 4U]) << 24U) | (static_cast<std::uint32_t>(buf[off + i * 4U + 1U]) << 16U) |
             (static_cast<std::uint32_t>(buf[off + i * 4U + 2U]) << 8U) | static_cast<std::uint32_t>(buf[off + i * 4U + 3U]);
    for (std::size_t i = 16U; i < 64U; ++i)
      w[i] = w[i - 16U] + (rotr(w[i - 15U], 7U) ^ rotr(w[i - 15U], 18U) ^ (w[i - 15U] >> 3U)) +
             w[i - 7U] + (rotr(w[i - 2U], 17U) ^ rotr(w[i - 2U], 19U) ^ (w[i - 2U] >> 10U));
    std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (std::size_t i = 0U; i < 64U; ++i) {
      const std::uint32_t t1 = hh + (rotr(e, 6U) ^ rotr(e, 11U) ^ rotr(e, 25U)) + ((e & f) ^ ((~e) & g)) + kK[i] + w[i];
      const std::uint32_t t2 = (rotr(a, 2U) ^ rotr(a, 13U) ^ rotr(a, 22U)) + ((a & b) ^ (a & c) ^ (b & c));
      hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(64U, '0');
  for (std::size_t i = 0U; i < 8U; ++i)
    for (std::size_t j = 0U; j < 8U; ++j) out[i * 8U + j] = kHex[(h[i] >> ((7U - j) * 4U)) & 0xFU];
  return out;
}

std::mutex& process_history_mutex() { static std::mutex m; return m; }

struct HistoryFileLock final {
  std::unique_lock<std::mutex> mem_lock;
  fs::path lock_path;
  bool owns_file = false;
  explicit HistoryFileLock(const fs::path& dir) : mem_lock(process_history_mutex()), lock_path(dir / ".lock") {
    std::error_code ec;
    fs::create_directories(dir, ec);
    for (int attempt = 0; attempt < 20 && fs::exists(lock_path, ec); ++attempt) {
      const auto wt = fs::last_write_time(lock_path, ec);
      if (!ec && (fs::file_time_type::clock::now() - wt) > std::chrono::seconds(30)) { fs::remove(lock_path, ec); break; }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (std::ofstream out(lock_path, std::ios::binary | std::ios::trunc); out.is_open()) { out << "lock\n"; owns_file = true; }
  }
  ~HistoryFileLock() { if (owns_file) { std::error_code ec; fs::remove(lock_path, ec); } }
};

Expected<std::string> read_file_bytes(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) return ErrorCode::container_open_failed;
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

Status write_string_atomic(const fs::path& path, std::string_view text) {
  return core::atomic_write_file(core::path_to_utf8(path),
                                 std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
}

std::string format_utc_iso8601() {
  const std::time_t tt = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  std::tm u{};
#if defined(_WIN32)
  gmtime_s(&u, &tt);
#else
  gmtime_r(&tt, &u);
#endif
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ", u.tm_year + 1900, u.tm_mon + 1, u.tm_mday, u.tm_hour, u.tm_min, u.tm_sec);
  return std::string(buf);
}

std::string format_rev_filename(std::uint64_t rev) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "r%04llu.json", static_cast<unsigned long long>(rev));
  return std::string(buf);
}

std::string sanitize_stem(std::string_view raw_stem, std::string_view full_filename) {
  std::string clean;
  bool modified = false;
  for (unsigned char ch : raw_stem) {
    if (clean.size() >= 48U) { modified = true; break; }
    const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.';
    clean.push_back(ok ? static_cast<char>(ch) : '_');
    if (!ok) modified = true;
  }
  while (!clean.empty() && (clean.front() == '.' || clean.front() == '_')) { clean.erase(clean.begin()); modified = true; }
  while (!clean.empty() && (clean.back() == '.' || clean.back() == '_')) { clean.pop_back(); modified = true; }
  if (clean.empty() || modified) {
    const std::string suffix = compute_sha256_hex(full_filename).substr(0U, 8U);
    return clean.empty() ? ("draft_" + suffix) : (clean + "_" + suffix);
  }
  return clean;
}

std::string normalize_note(std::string_view raw, std::string_view trigger, bool is_first) {
  auto is_ws = [](char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  std::size_t s = 0U, e = raw.size();
  while (s < e && is_ws(raw[s])) ++s;
  while (e > s && is_ws(raw[e - 1U])) --e;
  const std::string_view trimmed = raw.substr(s, e - s);
  if (trimmed.empty()) {
    if (trigger == "external") return "\xE5\xA4\x96\xE9\x83\xA8\xE4\xBF\xAE\xE6\x94\xB9";  // 外部修改
    if (is_first) return "\xE5\x88\x9D\xE5\xA7\x8B\xE7\x89\x88\xE6\x9C\xAC";               // 初始版本
    return "\xE6\x9B\xB4\xE6\x96\xB0\xE8\x8D\x89\xE7\xA8\xBF";                             // 更新草稿
  }
  std::size_t cp = 0U, cut = trimmed.size();
  for (std::size_t i = 0U; i < trimmed.size(); ++i)
    if ((static_cast<unsigned char>(trimmed[i]) & 0xC0U) != 0x80U) {
      if (cp == kMaxNoteCodepoints) { cut = i; break; }
      ++cp;
    }
  return (cut < trimmed.size()) ? (std::string(trimmed.substr(0U, cut)) + "\xE2\x80\xA6") : std::string(trimmed);
}

std::string effective_resource_root(const fs::path& draft_fs_path, std::string_view resource_root) {
  return resource_root.empty() ? core::path_to_utf8(draft_fs_path.parent_path()) : std::string(resource_root);
}

AssetFingerprint stat_asset_fingerprint(const PathResolver& resolver, std::string_view rel_path) {
  AssetFingerprint fp;
  fp.rel_path = std::string(rel_path);
  Expected<std::string> resolved = resolver.resolve(rel_path);
  if (!resolved) return fp;
  const fs::path p = core::utf8_to_path(resolved.value());
  std::error_code ec;
  const fs::file_status st = fs::status(p, ec);
  if (ec || !fs::exists(st)) return fp;
  fp.exists = true;
  fp.is_directory = fs::is_directory(st);
  if (!fp.is_directory) {
    if (const auto sz = fs::file_size(p, ec); !ec) fp.size_bytes = static_cast<std::uint64_t>(sz);
    if (const auto wt = fs::last_write_time(p, ec); !ec) {
      fp.mtime_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(wt.time_since_epoch()).count();
    }
    return fp;
  }
  for (const auto& ent : fs::recursive_directory_iterator(p, fs::directory_options::skip_permission_denied, ec)) {
    if (ec) break;
    std::error_code fec;
    if (!ent.is_regular_file(fec) || fec) continue;
    if (const auto sz = ent.file_size(fec); !fec) fp.size_bytes += static_cast<std::uint64_t>(sz);
    if (const auto wt = ent.last_write_time(fec); !fec)
      fp.mtime_ns = std::max<std::int64_t>(fp.mtime_ns, std::chrono::duration_cast<std::chrono::nanoseconds>(wt.time_since_epoch()).count());
  }
  return fp;
}

std::vector<AssetFingerprint> collect_asset_fingerprints(const DraftDocument& doc, std::string_view root_dir) {
  std::vector<AssetFingerprint> out;
  if (!doc.media) return out;
  std::set<std::string> rels;
  for (const auto& [id, asset] : doc.media->assets) {
    (void)id;
    if (!asset.path.empty()) rels.insert(asset.path);
    if (asset.idt.has_value() && !asset.idt->lut_path.empty()) rels.insert(asset.idt->lut_path);
  }
  PathResolver resolver{std::string(root_dir)};
  out.reserve(rels.size());
  for (const std::string& rel : rels) out.push_back(stat_asset_fingerprint(resolver, rel));
  return out;
}

std::vector<std::string> detect_drifted_assets(const std::vector<AssetFingerprint>& recorded, std::string_view root_dir) {
  std::vector<std::string> drifted;
  PathResolver resolver{std::string(root_dir)};
  for (const AssetFingerprint& rec : recorded) {
    const AssetFingerprint cur = stat_asset_fingerprint(resolver, rec.rel_path);
    if (cur.exists != rec.exists || cur.is_directory != rec.is_directory ||
        (rec.exists && (cur.size_bytes != rec.size_bytes || cur.mtime_ns != rec.mtime_ns))) {
      drifted.push_back(rec.rel_path);
    }
  }
  return drifted;
}

struct HistoryIndex {
  std::string draft_file;
  std::size_t max_entries = DraftHistoryStore::kDefaultMaxEntries;
  std::uint64_t next_rev = 1U;
  std::uint64_t cursor = 0U;
  std::vector<DraftHistoryEntry> entries;
};

Expected<HistoryIndex> load_index(const fs::path& index_path, std::string_view draft_filename) {
  HistoryIndex idx;
  idx.draft_file = std::string(draft_filename);
  std::error_code ec;
  if (!fs::exists(index_path, ec)) return idx;
  Expected<std::string> raw = read_file_bytes(index_path);
  if (!raw) return raw.error();
  const json j = json::parse(raw.value(), nullptr, false);
  if (j.is_discarded() || !j.is_object()) return ErrorCode::invalid_argument;
  idx.draft_file = j.value("draft_file", std::string(draft_filename));
  idx.max_entries = std::max<std::size_t>(1U, j.value("max_entries", idx.max_entries));
  idx.next_rev = std::max<std::uint64_t>(1U, j.value("next_rev", std::uint64_t{1U}));
  idx.cursor = j.value("cursor", std::uint64_t{0U});
  if (j.contains("entries") && j["entries"].is_array()) {
    for (const json& ej : j["entries"]) {
      if (!ej.is_object()) continue;
      DraftHistoryEntry e{ej.value("rev", std::uint64_t{0U}), ej.value("file", std::string{}), ej.value("ts", std::string{}),
                          ej.value("sha256", std::string{}), ej.value("trigger", std::string{}),
                          ej.value("change_level", std::string{"L3"}), ej.value("note", std::string{}), {}};
      if (ej.contains("assets") && ej["assets"].is_array())
        for (const json& aj : ej["assets"])
          if (aj.is_object())
            e.assets.push_back({aj.value("rel_path", std::string{}), aj.value("size_bytes", std::uint64_t{0U}),
                                aj.value("mtime_ns", std::int64_t{0}), aj.value("is_directory", false), aj.value("exists", false)});
      idx.entries.push_back(std::move(e));
    }
  }
  return idx;
}

Status save_index(const fs::path& index_path, const HistoryIndex& idx) {
  json entries_j = json::array();
  for (const DraftHistoryEntry& e : idx.entries) {
    json assets_j = json::array();
    for (const AssetFingerprint& fp : e.assets)
      assets_j.push_back({{"rel_path", fp.rel_path}, {"size_bytes", fp.size_bytes},
                          {"mtime_ns", fp.mtime_ns}, {"is_directory", fp.is_directory}, {"exists", fp.exists}});
    entries_j.push_back({{"rev", e.rev}, {"file", e.file}, {"ts", e.ts}, {"sha256", e.sha256},
                         {"trigger", e.trigger}, {"change_level", e.change_level}, {"note", e.note},
                         {"assets", std::move(assets_j)}});
  }
  const json root = {{"version", 1}, {"draft_file", idx.draft_file}, {"max_entries", idx.max_entries},
                     {"next_rev", idx.next_rev}, {"cursor", idx.cursor}, {"entries", std::move(entries_j)}};
  return write_string_atomic(index_path, root.dump(2) + "\n");
}

std::size_t find_cursor_index(const HistoryIndex& idx) noexcept {
  for (std::size_t i = 0U; i < idx.entries.size(); ++i) if (idx.entries[i].rev == idx.cursor) return i;
  return idx.entries.size();
}

std::string compute_change_level(const fs::path& hist_dir, const HistoryIndex& idx, const DraftDocument& next_doc) {
  const std::size_t cur_i = find_cursor_index(idx);
  if (cur_i >= idx.entries.size()) return "L3";
  const Expected<std::string> prev_raw = read_file_bytes(hist_dir / idx.entries[cur_i].file);
  if (!prev_raw) return "L3";
  const Expected<ParseResult> prev_parsed = parse_draft(prev_raw.value());
  if (!prev_parsed) return "L3";
  const DraftChangeLevel lvl = diff_draft_level(prev_parsed.value().document, next_doc);
  if (lvl == DraftChangeLevel::l3_media) return "L3";
  if (lvl == DraftChangeLevel::l2_topology) return "L2";
  return "L1";
}

Expected<HistoryRecordResult> record_snapshot_locked(const fs::path& draft_fs_path, const fs::path& hist_dir,
                                                     std::string_view resource_root, std::string_view trigger,
                                                     std::string_view note, std::size_t max_entries, HistoryIndex& idx) {
  Expected<std::string> raw = read_file_bytes(draft_fs_path);
  if (!raw) return raw.error();
  const std::string sha = compute_sha256_hex(raw.value());
  const std::size_t cur_i = find_cursor_index(idx);
  if (cur_i < idx.entries.size() && idx.entries[cur_i].sha256 == sha) {
    return HistoryRecordResult{false, idx.entries[cur_i].rev, idx.entries[cur_i].note, sha};
  }
  Expected<ParseResult> parsed = parse_draft(raw.value());
  if (!parsed) return parsed.error();

  std::error_code ec;
  if (cur_i < idx.entries.size() && cur_i + 1U < idx.entries.size()) {
    for (std::size_t i = cur_i + 1U; i < idx.entries.size(); ++i) fs::remove(hist_dir / idx.entries[i].file, ec);
    idx.entries.erase(idx.entries.begin() + static_cast<std::ptrdiff_t>(cur_i + 1U), idx.entries.end());
  }

  const std::uint64_t new_rev = idx.next_rev++;
  const std::string rev_file = format_rev_filename(new_rev);
  if (const Status wr = write_string_atomic(hist_dir / rev_file, raw.value()); !wr.ok()) return wr.error();

  DraftHistoryEntry entry{new_rev, rev_file, format_utc_iso8601(), sha,
                          trigger.empty() ? "manual" : std::string(trigger),
                          compute_change_level(hist_dir, idx, parsed.value().document),
                          normalize_note(note, trigger.empty() ? "manual" : trigger, idx.entries.empty()),
                          collect_asset_fingerprints(parsed.value().document, effective_resource_root(draft_fs_path, resource_root))};
  idx.max_entries = std::max<std::size_t>(1U, max_entries);
  idx.entries.push_back(entry);
  idx.cursor = new_rev;
  while (idx.entries.size() > idx.max_entries) {
    fs::remove(hist_dir / idx.entries.front().file, ec);
    idx.entries.erase(idx.entries.begin());
  }
  if (const Status si = save_index(hist_dir / "index.json", idx); !si.ok()) return si.error();
  return HistoryRecordResult{true, new_rev, std::move(entry.note), sha};
}

enum class RestoreMode : std::uint8_t { undo, redo, target_rev };

Expected<HistoryRestoreResult> restore_impl(std::string_view draft_path, std::string_view resource_root,
                                            RestoreMode mode, std::size_t steps, std::uint64_t target_rev) {
  if (draft_path.empty() || (mode != RestoreMode::target_rev && steps == 0U)) return ErrorCode::invalid_argument;
  const fs::path draft_fs_path = core::utf8_to_path(draft_path);
  const fs::path hist_dir = core::utf8_to_path(DraftHistoryStore::history_dir_for(draft_path));
  HistoryFileLock lock(hist_dir);
  Expected<HistoryIndex> loaded = load_index(hist_dir / "index.json", core::path_to_utf8(draft_fs_path.filename()));
  if (!loaded) return loaded.error();
  HistoryIndex idx = std::move(loaded.value());
  if (idx.entries.empty()) return ErrorCode::not_ready;

  bool auto_saved = false;
  if (const std::size_t pre_i = find_cursor_index(idx); pre_i < idx.entries.size()) {
    if (const Expected<std::string> disk_raw = read_file_bytes(draft_fs_path);
        disk_raw && compute_sha256_hex(disk_raw.value()) != idx.entries[pre_i].sha256) {
      const Expected<HistoryRecordResult> ext =
          record_snapshot_locked(draft_fs_path, hist_dir, resource_root, "external", {}, idx.max_entries, idx);
      auto_saved = (ext && ext.value().recorded);
    }
  }
  const std::size_t cur_i = find_cursor_index(idx);
  if (cur_i >= idx.entries.size()) return ErrorCode::not_ready;
  std::size_t dst_i = idx.entries.size();
  if (mode == RestoreMode::undo) {
    if (cur_i == 0U) return ErrorCode::not_ready;
    dst_i = (steps >= cur_i) ? 0U : (cur_i - steps);
  } else if (mode == RestoreMode::redo) {
    if (cur_i + 1U >= idx.entries.size()) return ErrorCode::not_ready;
    dst_i = std::min(idx.entries.size() - 1U, cur_i + steps);
  } else {
    for (std::size_t i = 0U; i < idx.entries.size(); ++i) if (idx.entries[i].rev == target_rev) { dst_i = i; break; }
    if (dst_i >= idx.entries.size()) return ErrorCode::invalid_argument;
  }

  const DraftHistoryEntry& target = idx.entries[dst_i];
  Expected<std::string> snap_raw = read_file_bytes(hist_dir / target.file);
  if (!snap_raw) return snap_raw.error();
  if (const Status wr = write_string_atomic(draft_fs_path, snap_raw.value()); !wr.ok()) return wr.error();
  const std::uint64_t from_rev = idx.cursor;
  idx.cursor = target.rev;
  if (const Status si = save_index(hist_dir / "index.json", idx); !si.ok()) return si.error();
  return HistoryRestoreResult{
      from_rev, target.rev, target.note, auto_saved,
      detect_drifted_assets(target.assets, effective_resource_root(draft_fs_path, resource_root))};
}

}  // namespace

std::string DraftHistoryStore::history_dir_for(std::string_view draft_path) {
  const fs::path p = core::utf8_to_path(draft_path);
  const fs::path parent = p.has_parent_path() ? p.parent_path() : fs::path(".");
  return core::path_to_utf8(parent / ".yacut-history" /
                            sanitize_stem(core::path_to_utf8(p.stem()), core::path_to_utf8(p.filename())));
}

Expected<HistoryRecordResult> DraftHistoryStore::record_snapshot(
    std::string_view draft_path, std::string_view resource_root, std::string_view trigger,
    std::string_view note, std::size_t max_entries) {
  if (draft_path.empty() || max_entries == 0U) return ErrorCode::invalid_argument;
  const fs::path draft_fs_path = core::utf8_to_path(draft_path);
  const fs::path hist_dir = core::utf8_to_path(history_dir_for(draft_path));
  HistoryFileLock lock(hist_dir);
  Expected<HistoryIndex> loaded = load_index(hist_dir / "index.json", core::path_to_utf8(draft_fs_path.filename()));
  if (!loaded) return loaded.error();
  return record_snapshot_locked(draft_fs_path, hist_dir, resource_root, trigger, note, max_entries, loaded.value());
}

Expected<HistoryRestoreResult> DraftHistoryStore::undo(std::string_view draft_path, std::string_view resource_root, std::size_t steps) { return restore_impl(draft_path, resource_root, RestoreMode::undo, steps, 0U); }
Expected<HistoryRestoreResult> DraftHistoryStore::redo(std::string_view draft_path, std::string_view resource_root, std::size_t steps) { return restore_impl(draft_path, resource_root, RestoreMode::redo, steps, 0U); }
Expected<HistoryRestoreResult> DraftHistoryStore::restore(std::string_view draft_path, std::string_view resource_root, std::uint64_t target_rev) { return restore_impl(draft_path, resource_root, RestoreMode::target_rev, 0U, target_rev); }

Expected<HistoryListResult> DraftHistoryStore::list(std::string_view draft_path, std::size_t limit) {
  if (draft_path.empty()) return ErrorCode::invalid_argument;
  const fs::path draft_fs_path = core::utf8_to_path(draft_path);
  const fs::path index_path = core::utf8_to_path(history_dir_for(draft_path)) / "index.json";
  std::lock_guard<std::mutex> mem_lock(process_history_mutex());
  std::error_code ec;
  if (!fs::exists(index_path, ec)) return HistoryListResult{};
  Expected<HistoryIndex> loaded = load_index(index_path, core::path_to_utf8(draft_fs_path.filename()));
  if (!loaded) return loaded.error();
  const HistoryIndex& idx = loaded.value();
  const std::size_t cur_i = find_cursor_index(idx);
  HistoryListResult out{idx.cursor, idx.max_entries, (cur_i < idx.entries.size() && cur_i > 0U),
                        (cur_i < idx.entries.size() && cur_i + 1U < idx.entries.size()), {}};
  if (limit == 0U || idx.entries.size() <= limit) out.entries = idx.entries;
  else out.entries.assign(idx.entries.end() - static_cast<std::ptrdiff_t>(limit), idx.entries.end());
  return out;
}

Status DraftHistoryStore::clear(std::string_view draft_path) {
  if (draft_path.empty()) return ErrorCode::invalid_argument;
  const fs::path hist_dir = core::utf8_to_path(history_dir_for(draft_path));
  std::lock_guard<std::mutex> mem_lock(process_history_mutex());
  std::error_code ec;
  if (fs::exists(hist_dir, ec)) { fs::remove_all(hist_dir, ec); if (ec) return ErrorCode::container_write_failed; }
  if (const fs::path p = hist_dir.parent_path(); fs::exists(p, ec) && fs::is_empty(p, ec)) fs::remove(p, ec);
  return {};
}

}  // namespace yacut::draft
