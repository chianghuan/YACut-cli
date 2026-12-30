// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 草稿解析、序列化与编译加载（design D7）。
//
// 架构分层：
// 1. parse_draft(json) -> DraftDocument：纯解析与归一化（零文件 IO），产出三段式不可变
//    结构化内存模型（L3 media / L2 topology / L1 params）；nlohmann/json.hpp 严格隔离在
//    draft_loader.cpp 单个 TU 内，不污染公共头文件；
// 2. serialize_draft(document) -> json：将结构化模型无损序列化为紧凑 JSON（省略默认值）；
// 3. compile_draft(document, paths, opener, id_registry) -> LoadResult：打开素材并编译为
//    运行时 Timeline / EffectParams；
// 4. load_draft(json, ...) 串联 parse_draft + compile_draft，保持既有单步入口兼容。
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
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/core/timeline/timeline.hpp"
#include "yacut/draft/draft_asset.hpp"
#include "yacut/draft/draft_model.hpp"
#include "yacut/export.hpp"
#include "yacut/draft/draft_path.hpp"

namespace yacut::draft {

using core::AssetId;
using core::ClipId;
using core::EffectId;
using core::EffectParams;
using core::Expected;
using core::Timeline;
using core::TrackId;

// 持久化的草稿字符串 ID -> 运行时整数 ID 映射表（单调递增发号，零碰撞、跨 load 稳定）。
// 约定：
// - assets 内 asset_id 全局唯一；
// - 同一序列层内 track_id 唯一；
// - 同一轨道内 clip_id 唯一（运行时键按 [scope]\0track_id\0clip_id 拼接，不同轨同名 clip 互不冲突）。
// NOLINTNEXTLINE(bugprone-exception-escape) — MSVC std::unordered_map move ctor is not noexcept
class YACUT_API DraftIdRegistry {
 public:
  AssetId intern_asset(std::string_view asset_id);
  TrackId intern_track(std::string_view scoped_track_key);
  ClipId intern_clip(std::string_view scoped_clip_key);
  EffectId intern_effect(std::string_view effect_id);

  std::optional<AssetId> find_asset(std::string_view asset_id) const;
  std::optional<TrackId> find_track(std::string_view scoped_track_key) const;
  std::optional<ClipId> find_clip(std::string_view scoped_clip_key) const;
  std::optional<EffectId> find_effect(std::string_view effect_id) const;

  // 反向查可读草稿 ID（供调试转储 dump_plan 使用）。
  std::optional<std::string> find_asset_name(AssetId id) const;
  std::optional<std::string> find_track_name(TrackId id) const;
  std::optional<std::string> find_clip_name(ClipId id) const;
  std::optional<std::string> find_effect_name(EffectId id) const;

  static std::string make_track_key(std::string_view scope, std::string_view track_id);
  static std::string make_clip_key(std::string_view scope, std::string_view track_id,
                                   std::string_view clip_id);

 private:
  std::unordered_map<std::string, AssetId> assets_;
  std::unordered_map<std::string, TrackId> tracks_;
  std::unordered_map<std::string, ClipId> clips_;
  std::unordered_map<std::string, EffectId> effects_;
  AssetId next_asset_id_ = 1;
  TrackId next_track_id_ = 1;
  ClipId next_clip_id_ = 1;
  EffectId next_effect_id_ = 1;
};

// 编译期解析后的素材/特效包绑定条目：
// - 常规文件型素材/资源包：is_logical_effect_package == false，resolved_path 指向落盘路径；
// - 逻辑注册特效包（未在 L3 assets{} 声明，由 EffectPackageRegistry 按 logical_id 注册）：
//   is_logical_effect_package == true，logical_id 为草稿引用的逻辑 package_id。
struct DraftAssetBinding {
  AssetId id = 0;
  std::string draft_id;
  std::string resolved_path;
  bool is_logical_effect_package = false;
  std::string logical_id;
  bool is_inline_effect = false;
  bool is_inline_vector = false;

  bool operator==(const DraftAssetBinding&) const noexcept = default;
};

struct DraftAssetIdtBinding {
  std::string resolved_lut_path;
  core::TransferFunction output_transfer = core::TransferFunction::unspecified;
  core::ColorPrimaries output_primaries = core::ColorPrimaries::unspecified;
  std::optional<DraftAssetColorOverride> color_override = std::nullopt;

  bool operator==(const DraftAssetIdtBinding&) const noexcept = default;
};

// 一次加载的编译产物：同时携带规范化后的结构化 DraftDocument 快照与运行时产物。
// NOLINTNEXTLINE(bugprone-exception-escape) — MSVC std::unordered_map move ctor is not noexcept
struct LoadResult {
  DraftDocument document;
  Timeline timeline;
  // 草稿画布尺寸（像素）：播放合成固定按此尺寸出图。
  std::uint32_t canvas_width = 0;
  std::uint32_t canvas_height = 0;
  // 成功打开的素材：草稿 asset id -> AssetId。打开失败的素材不在表中，
  // 其片段以 Clip::offline 标记保留。
  std::unordered_map<std::string, AssetId> assets;
  // 成功打开的素材：AssetId -> 解析后的平台路径。
  std::unordered_map<AssetId, std::string> asset_paths;
  // 素材级 IDT（.cube 3D LUT + 补转线性语义）解析结果。
  std::unordered_map<AssetId, DraftAssetIdtBinding> asset_idts;
  // 完整素材与特效包绑定表（同时覆盖 L3 路径型资源包与逻辑注册 package_id 资源包）。
  std::unordered_map<AssetId, DraftAssetBinding> asset_bindings;
  // 逻辑注册特效包快捷索引：AssetId -> logical package_id（供宿主经 EffectPackageRegistry 解析）。
  std::unordered_map<AssetId, std::string> logical_effect_packages;
  // 轨道 id 原值 -> 运行时 TrackId。
  std::unordered_map<std::string, TrackId> track_ids;
  std::unordered_map<TrackId, TrackKind> track_kinds;
  // tracks[] 原顺序，即界面回显顺序；下标即显示位置。
  std::vector<TrackId> track_order;
  // 轨道级修饰（含由 DraftTrack::transitions 编译出的 TransitionBindingSpec 列表）。
  std::unordered_map<TrackId, core::TrackModifierSpec> track_modifiers;
  // 片段级特效链（由 DraftClip::effects 编译出的 ClipEffectSpec 列表）。
  std::unordered_map<ClipId, std::vector<core::ClipEffectSpec>> clip_effects;
  // 0 输入生成器片段规格（默认 sizing_mode 与输出端口数）。
  std::unordered_map<ClipId, core::GeneratorClipSpec> generator_clips;
  // 转场/特效 id 原值 -> 运行时 EffectId。
  std::unordered_map<std::string, EffectId> effect_ids;
  EffectParams effect_params;
  // 非致命异常；不影响加载成功。
  std::vector<std::string> warnings;
};

// 轻量零依赖 SVG <svg viewBox="..." width="..." height="..."> 根标签尺寸嗅探（零文件 IO）。
YACUT_API std::optional<DraftViewBox> sniff_svg_view_box(std::string_view svg_xml) noexcept;

// 纯解析：将草稿 JSON 文本解析并归一化为三段式 DraftDocument（零文件 IO、零 AssetOpener）。
YACUT_API Expected<ParseResult> parse_draft(std::string_view json);

// 序列化：将结构化 DraftDocument 编码为紧凑三段式草稿 JSON（自动省略与默认值相等的字段）。
// indent < 0 输出单行紧凑 JSON；indent >= 0 输出对应缩进的美化 JSON。
YACUT_API std::string serialize_draft(const DraftDocument& document, int indent = 2);

// L1 参数局部合并（RFC 7396 Merge Patch 语义）：
// 将 params_json（形如 {"tracks":{...},"clips":{...}}）增量合并到 target 上：
// - 未出现的字段保持 target 原值不变；
// - 显式为 null 的字段重置为对应默认值；
// - 孤儿 track_id / clip_id 静默忽略；
// - JSON 语法错误或顶层非对象返回 ErrorCode::invalid_argument 且不修改 target。
YACUT_API core::Status apply_params_patch(DraftParams& target, const DraftTopology& topology,
                                          std::string_view params_json,
                                          std::vector<std::string>* warnings = nullptr);

// 编译加载：将内存结构化 DraftDocument 绑定素材路径、打开素材并编译为运行时 LoadResult。
// id_registry 非空时跨多次编译保持 AssetId / TrackId / ClipId 稳定；为空时使用本次临时表。
YACUT_API Expected<LoadResult> compile_draft(const DraftDocument& document,
                                             const PathResolver& paths, AssetOpener& opener,
                                             DraftIdRegistry* id_registry = nullptr);

// 纯 L1 参数编译：零文件 IO、零 Timeline 重建，仅按既有 DraftIdRegistry 将
// document.params 中的视频变换参数编译为运行时 EffectParams 快照。
YACUT_API EffectParams build_effect_params(const DraftDocument& document,
                                           const DraftIdRegistry& id_registry);

// 判断两份同拓扑文档在音频 L1 参数（volume / mute / fade_in / fade_out）上是否一致。
// （当前运行时音频参数仍存于 Timeline::Clip，用于判定 L1 变更能否纯走 EffectParamsVersion 热更。）
YACUT_API bool draft_audio_params_equal(const DraftDocument& prev,
                                        const DraftDocument& next) noexcept;

// 便捷入口：串联 parse_draft + compile_draft。
YACUT_API Expected<LoadResult> load_draft(std::string_view json, const PathResolver& paths,
                                          AssetOpener& opener,
                                          DraftIdRegistry* id_registry = nullptr);

}  // namespace yacut::draft
