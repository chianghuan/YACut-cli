// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 线程安全字体资产注册表与不可变快照（零第三方头文件依赖）。
//
// 架构契约：
// 1. 控制面（UI 线程）零磁盘 IO：register_font_path() 仅记录轻量路径元信息；
// 2. 后台预加载（preload_all）与渲染期按需加载（load_or_get）共用 Single-Flight
//    （std::mutex + std::condition_variable），绝不持锁执行磁盘 IO；
// 3. HarfBuzz hb_face_t / hb_font_t 经 hb_blob_create(HB_MEMORY_MODE_READONLY) +
//    hb_ot_font_set_funcs() 构建并置为不可变，跨线程无锁并发只读安全；
// 4. 拒绝 .woff2（ErrorCode::unsupported_format），支持 .ttf/.otf/.ttc/.otc/.woff；
// 5. UAX #29 逐字素簇 Fallback 链（尊重 U+FE0E / U+FE0F 变体选择符）。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "yacut/core/error.hpp"
#include "yacut/core/runtime/cancel_view.hpp"
#include "yacut/export.hpp"

namespace yacut::text {

using FontBuffer = std::vector<std::uint8_t>;

enum class FontDiscoveryMode : std::uint8_t {
  bundled_only = 0,     // 无头/CI 默认：严格确定性，不扫描系统字体目录
  system_fallback = 1,  // 允许扫描 OS 系统字体目录作为兜底
};

enum class FontFallbackRole : std::uint8_t {
  none = 0,
  latin,
  cjk,
  emoji,
};

struct FontVarAxisInfo {
  std::uint32_t tag = 0;  // OpenType 4-byte tag (e.g. 'wght')
  float min_value = 0.0F;
  float default_value = 0.0F;
  float max_value = 0.0F;
};

struct FontFaceMetadata {
  std::string font_id;
  std::uint32_t face_index = 0;
  std::uint32_t num_faces_in_collection = 1;
  std::string family_name;
  std::uint16_t weight = 400;
  bool italic = false;
  bool is_variable = false;
  bool has_color_table = false;
  std::uint16_t units_per_em = 1000;
  std::vector<FontVarAxisInfo> var_axes;
};

// 不可变单字面句柄（持有 FontBuffer 与不可变 hb_face_t / hb_font_t）。
class YACUT_API FontFaceHandle {
 public:
  struct Impl;

  FontFaceHandle() noexcept = default;
  explicit FontFaceHandle(std::shared_ptr<const Impl> impl) noexcept;

  bool valid() const noexcept { return impl_ != nullptr; }
  explicit operator bool() const noexcept { return valid(); }

  const FontFaceMetadata& metadata() const noexcept;
  std::shared_ptr<const FontBuffer> buffer() const noexcept;
  bool has_glyph(char32_t codepoint) const noexcept;
  std::uint32_t nominal_glyph(char32_t codepoint) const noexcept;

  // 供 text_layout.cpp / text_rasterizer.cpp 内部使用的不透明指针（零三方头泄漏）。
  const void* raw_hb_face() const noexcept;
  const void* raw_hb_font() const noexcept;
  std::uint64_t cache_key_id() const noexcept;

 private:
  std::shared_ptr<const Impl> impl_;
};

struct FontResolveRequest {
  std::string_view span_font_asset_id;
  std::string_view clip_font_asset_id;
  std::string_view font_family;
  std::uint16_t font_weight = 400;
  bool italic = false;
};

struct FontResolveResult {
  FontFaceHandle face;
  bool missing_glyph = false;
};

// 不可变字体注册表快照（线程安全，支持并发按需 Single-Flight 加载）。
class YACUT_API FontRegistrySnapshot {
 public:
  struct State;

  FontRegistrySnapshot() noexcept = default;
  explicit FontRegistrySnapshot(std::shared_ptr<State> state) noexcept;

  bool valid() const noexcept { return state_ != nullptr; }
  FontDiscoveryMode discovery_mode() const noexcept;

  // 后台预加载全部已登记字体（受 CancelView 取消治理）。
  core::Status preload_all(core::CancelView cancel = {},
                           std::uint64_t token_epoch = 0) const;

  // 线程安全按需加载或命中缓存（Single-Flight 去重，绝不持锁读盘）。
  core::Expected<FontFaceHandle> load_or_get(std::string_view font_id,
                                             std::uint32_t face_index = 0) const;

  // 枚举同一字体文件（.ttc/.otc）内全部子字面。
  core::Expected<std::vector<FontFaceHandle>> enumerate_collection(
      std::string_view font_id) const;

  // 仅查内存已就绪状态（纯只读、零磁盘 IO，供 UI 线程 query_clip_bounds/hit_test 使用）。
  std::optional<FontFaceHandle> try_get_loaded(std::string_view font_id,
                                               std::uint32_t face_index = 0) const;

  // 按 UAX #29 字素簇解析最佳字面（尊重 U+FE0E / U+FE0F，执行完整 Fallback 链）。
  FontResolveResult resolve_grapheme(std::u32string_view grapheme_cluster,
                                     const FontResolveRequest& req) const;

  // 供测试与诊断查询已注册字体 ID 列表。
  std::vector<std::string> registered_font_ids() const;

 private:
  std::shared_ptr<State> state_;
};

// 可变字体注册表（控制面登记路径或内存字节，产出不可变 FontRegistrySnapshot）。
class YACUT_API FontRegistry {
 public:
  static constexpr std::size_t kMaxFontFileBytes = 128ULL * 1024ULL * 1024ULL;

  explicit FontRegistry(FontDiscoveryMode mode = FontDiscoveryMode::bundled_only);
  ~FontRegistry();

  FontRegistry(const FontRegistry&) = delete;
  FontRegistry& operator=(const FontRegistry&) = delete;

  void set_discovery_mode(FontDiscoveryMode mode);
  FontDiscoveryMode discovery_mode() const;

  // 零磁盘 IO 路径登记（仅校验扩展名，拒绝 .woff2 返回 ErrorCode::unsupported_format）。
  core::Status register_font_path(std::string font_id, std::string file_path,
                                  std::uint32_t face_index = 0,
                                  FontFallbackRole fallback_role = FontFallbackRole::none);

  // 直接登记内存字节（适用于内置字体或测试夹具）。
  core::Status register_font_bytes(std::string font_id, FontBuffer bytes,
                                   std::uint32_t face_index = 0,
                                   FontFallbackRole fallback_role = FontFallbackRole::none);

  // 产出不可变快照（内部共享 Single-Flight 加载态，控制面后续修改不影响已有快照）。
  FontRegistrySnapshot clone_snapshot() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace yacut::text
