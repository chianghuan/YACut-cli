// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 每帧声明式微计算图（RenderPlan IR）：
//
// 核心思想：
// 1. 将「时间线/节点图拓扑」与「重型解码/GPU 资源生命周期」彻底正交解耦；
// 2. 给定任意 pts，纯函数 build_render_plan() 只产出本帧真正活跃的 3~15 个轻量值节点
//    （不含任何裸指针、解码器、文件句柄、锁或显存资源），天然支持跨线程快照传递；
// 3. 统一自然表达：
//    - 非活跃轨道零节点、零扇出；
//    - 2/3/4 输入交叠转场（每个参与片段各自先过 ColorNormalizeOp 与单片段滤镜，再汇入 TransitionOp）；
//    - 调节层（Adjustment Layer，收口下方已合图并施加滤镜后继续向上叠加）；
//    - 跨轨遮罩（Track Matte）与 1-to-N 扇出共享（同一帧内复用同一个 NodeId）；
//    - 无限层复合片段嵌套（Compound Clip，递归编译子时间线并叠加变速/倒放时间映射）；
//    - Dry-Run 前瞻预热（对 pts + dir * lookahead 跑同一纯函数并提取全部 ClipDecodeOp）。
// 4. 本头属于平台无关核心层，零 OS SDK / FFmpeg / HAL 头文件依赖。

#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "yacut/core/runtime/effect_params.hpp"
#include "yacut/core/runtime/request.hpp"
#include "yacut/core/timeline/timeline.hpp"
#include "yacut/export.hpp"

namespace yacut::core {

using NodeId = std::uint32_t;
using PortIndex = std::uint8_t;

inline constexpr NodeId kInvalidNodeId = std::numeric_limits<NodeId>::max();
inline constexpr PortIndex kMaxSpanEffectOutlets = 16;
inline constexpr std::uint32_t kMaxCompoundDepth = 8;

// 精确指向某上游节点的某个输出口（支持多 Outlet 与 1-to-N 扇出）。
struct PortRef {
  NodeId node = kInvalidNodeId;
  PortIndex port = 0;

  bool operator==(const PortRef& other) const noexcept = default;
};

// ---- 各算子纯值参数 ------------------------------------------------------

struct ClipDecodeOp {
  ClipId clip_id = 0;
  TrackId track_id = 0;
  AssetId asset_id = 0;
  std::uint32_t layer = 0;
  Timestamp source_ts{0};
  Timestamp source_in{0};
  Timestamp source_out{0};
  double speed = 1.0;
  bool reversed = false;
  // 若该解码参与交叠转场（需双/多路并发不可被抢占），标记为 true 供预热器采用两段式策略。
  bool is_overlap_transition = false;
  // 源素材越界采样策略（由 Clip::overflow_policy 透传至解码算子）。
  EdgeOverflowPolicy overflow_policy = EdgeOverflowPolicy::transparent;
};

struct ImageLoadOp {
  ClipId clip_id = 0;
  TrackId track_id = 0;
  AssetId asset_id = 0;
  std::uint32_t layer = 0;
};

// 局部 Span 特效互斥桶出口描述（Disjoint Bucket Partitioning）：
// port 0 为普通底字 + 共享底板；port 1..k 对应各不相同的非空局部特效链。
struct SpanEffectOutlet {
  PortIndex port = 1;
  // 该互斥桶覆盖的一个或多个不相交 UTF-32 码点半开区间 [start, end)。
  std::vector<std::pair<std::uint32_t, std::uint32_t>> codepoint_ranges;
  // 按声明顺序施加于该互斥桶的特效实例 ID 链。
  std::vector<EffectId> effect_ids;

  bool operator==(const SpanEffectOutlet&) const noexcept = default;
};

struct TextRenderOp {
  ClipId clip_id = 0;
  TrackId track_id = 0;
  std::uint32_t layer = 0;
  Timestamp local_ts{0};
  std::uint32_t logical_canvas_width = 0;
  std::uint32_t logical_canvas_height = 0;
  std::uint32_t canvas_width = 0;
  std::uint32_t canvas_height = 0;
  double raster_scale = 1.0;
  PortIndex output_count = 1;
  // port 1..(output_count-1) 的局部特效互斥桶元数据（空表示单出口无局部特效）。
  std::vector<SpanEffectOutlet> span_effect_outlets;
};

struct GeneratorOp {
  ClipId clip_id = 0;
  TrackId track_id = 0;
  AssetId asset_id = 0;
  std::uint32_t layer = 0;
  Timestamp local_ts{0};
  Timestamp clip_timeline_start{0};
  float progress = 0.0F;
  double duration_sec = 0.0;
  std::uint32_t logical_canvas_width = 0;
  std::uint32_t logical_canvas_height = 0;
  std::uint32_t canvas_width = 0;
  std::uint32_t canvas_height = 0;
  double raster_scale = 1.0;
  LayerSizingMode sizing_mode = LayerSizingMode::fit_canvas;
  PortIndex output_count = 1;
  EdgeOverflowPolicy overflow_policy = EdgeOverflowPolicy::transparent;
  EvaluatedVectorStyle vector_style{};
  std::vector<NamedEvaluatedParam> evaluated_args;
};

// 将原始解码帧或图片帧归一化到统一工作空间（RGBA16F/BGRA8 / 展示朝向与 SAR）。
// max_output_width / max_output_height 为建图期按画布与片段全周期最大缩放反推的静态分桶上限
// （0 表示不限制，保持素材原生分辨率），用于控制多轨 4K/8K 源片的中间显存占用。
struct ColorNormalizeOp {
  ClipId clip_id = 0;
  AssetId asset_id = 0;
  std::uint32_t max_output_width = 0;
  std::uint32_t max_output_height = 0;
  // 阶段 1 HDR 参考白亮度缩放系数（working_hdr_passthrough 时为 reference_white_nits / 203.0，默认 1.0）。
  double luminance_scale = 1.0;
};

struct EffectOp {
  std::string kind;
  EffectId instance_id = 0;
  AssetId package_asset_id = 0;
  Timestamp local_ts{0};
  Timestamp clip_timeline_start{0};
  float progress = 0.0F;
  double duration_sec = 0.0;
  double intensity = 1.0;
  bool bypass = false;
  std::vector<NamedEvaluatedParam> evaluated_args{};
  std::string builtin_name{};
  AssetId lut_asset_id = 0;
};

struct CompositorLayerDesc {
  TrackId track = 0;
  ClipId clip = 0;
  std::uint32_t layer = 0;
  Timestamp clip_timeline_start{0};
  LayerTransform transform{};
  double opacity = 1.0;
  LayerCrop crop{};
  BlendMode blend_mode = BlendMode::source_over;
  LayerSizingMode sizing_mode = LayerSizingMode::fit_canvas;
  // 纹理相对物理画布的过采样倍率（native_size 模式下 quad_w = src_w / tex_scale，默认 1.0）。
  double tex_scale = 1.0;
  // 紧凑内容区相对外扩纹理四边的归一化内缩 [0.0, 1.0)（全 0 表示无特效外扩留白）。
  LayerCrop content_rect{};
  // true 表示该图层来自 TransitionOp 输出：输入片段各自的 transform/crop 已在转场内归一化到画布，
  // 外层 CompositorOp 与 L1 缓存热更不得再次叠加任一参与片段的 transform/crop。
  bool is_transition_output = false;
};

struct TransitionOp {
  std::string mode = "hard_cut";
  float progress = 0.0F;
  TrackId track_id = 0;
  // 输出画布：与 CompositorOp 同源（SequenceSpec.canvas_*）。
  // 不允许用素材尺寸兜底，否则转场期间分辨率与几何会随素材尺寸跳变。
  std::uint32_t canvas_width = 0;
  std::uint32_t canvas_height = 0;
  // 动态特效包转场绑定与每帧求值结果（纯值快照，保持 RenderPlan 跨线程无锁）。
  EffectId instance_id = 0;
  AssetId package_asset_id = 0;
  bool bypass = false;
  double duration_sec = 0.0;
  std::vector<NamedEvaluatedParam> evaluated_args;
  // 各输入片段进入转场前的图层几何/裁剪/透明度快照（由 RenderPlan 构建及 L1 缓存热更填充）。
  std::vector<CompositorLayerDesc> input_layers;
};

enum class MaskMode : std::uint8_t {
  alpha = 0,
  inv_alpha = 1,
  luma = 2,
  inv_luma = 3,
};

inline constexpr const char* mask_mode_name(MaskMode mode) noexcept {
  switch (mode) {
    case MaskMode::alpha:
      return "alpha";
    case MaskMode::inv_alpha:
      return "inv_alpha";
    case MaskMode::luma:
      return "luma";
    case MaskMode::inv_luma:
      return "inv_luma";
  }
  return "alpha";
}

struct MaskApplyOp {
  MaskMode mode = MaskMode::alpha;
  std::uint32_t canvas_width = 0;
  std::uint32_t canvas_height = 0;
  std::uint32_t logical_canvas_width = 0;
  std::uint32_t logical_canvas_height = 0;
  CompositorLayerDesc content_layer{};
  CompositorLayerDesc matte_layer{};
};

struct CompositorOp {
  std::uint32_t canvas_width = 0;
  std::uint32_t canvas_height = 0;
  std::vector<CompositorLayerDesc> layers;
  // 可选局部清屏覆写：std::nullopt 时沿用全局设置；内部子 CompositorOp 显式置为 true。
  std::optional<bool> clear_transparent = std::nullopt;
};

using RenderOp = std::variant<ClipDecodeOp, ImageLoadOp, TextRenderOp, GeneratorOp,
                              ColorNormalizeOp, EffectOp, TransitionOp, MaskApplyOp,
                              CompositorOp>;

struct RenderNode {
  NodeId id = 0;
  std::vector<PortRef> inputs;
  PortIndex output_count = 1;
  RenderOp op;
};

struct RenderPlan {
  Timestamp timeline_ts{0};
  // 当前拓扑模板的有效时间区间 [valid_start, valid_end)：只要下一帧 pts 落在此区间内且
  // 时间线版本未变，可直接复用拓扑结构、仅原地刷新时间戳与转场进度。
  Timestamp valid_start{0};
  Timestamp valid_end{0};
  std::vector<RenderNode> nodes;
  NodeId root = kInvalidNodeId;

  bool empty() const noexcept { return nodes.empty() || root == kInvalidNodeId; }
};

// ---- 声明式规划输入（扩展 Timeline 的编辑期元信息）-------------------------

struct SequenceSpec;

struct ClipEffectSpec {
  std::string kind;
  EffectId instance_id = 0;
  PortIndex output_count = 1;  // 如 AI 抠像设为 2（port 0 = RGB，port 1 = AlphaMask）
  double intensity = 1.0;
  AssetId package_asset_id = 0;
  // 可选 UTF-32 码点半开区间 [span_start, span_end)：空表示整段特效，非空表示局部 span 特效。
  std::optional<std::uint32_t> span_start = std::nullopt;
  std::optional<std::uint32_t> span_end = std::nullopt;
  std::string builtin_name{};
  AssetId lut_asset_id = 0;

  bool is_span_effect() const noexcept {
    return span_start.has_value() && span_end.has_value() && *span_end > *span_start;
  }
};

struct TransitionBindingSpec {
  ClipId from_clip = 0;
  ClipId to_clip = 0;
  EffectId instance_id = 0;
  AssetId package_asset_id = 0;
  std::string mode = "hard_cut";

  bool operator==(const TransitionBindingSpec&) const noexcept = default;
};

struct TrackModifierSpec {
  // 调节层：先将下方已积累图层合成为中间底图，施加 effects 后作为新底图继续向上叠加。
  bool is_adjustment_layer = false;
  std::vector<ClipEffectSpec> adjustment_effects;

  // 辅助遮罩隐身轨：仅在被 matte_source_track 引用时按需编译，不直接进入主 CompositorOp。
  bool is_guide_track = false;

  // 跨轨遮罩（Track Matte）：引用另一条轨或指定特效实例的输出口（如 AI 抠像的 port 1 / "mask"）作为本轨遮罩。
  std::optional<TrackId> matte_source_track;
  std::optional<EffectId> matte_source_effect;
  PortIndex matte_source_port = 0;
  std::string matte_source_port_name;
  MaskMode matte_mode = MaskMode::alpha;

  // 交叠转场扩展：无绑定包时默认 hard_cut 硬切兜底；支持按 (from_clip, to_clip) 绑定多条不同 .yafx 转场，
  // 未命中时回退 transition_mode；可选第 3/4 输入转场素材（如 Luma Wipe Matte / Overlay）。
  std::string transition_mode = "hard_cut";
  std::vector<TransitionBindingSpec> transitions;
  std::vector<Clip> transition_extra_clips;
};

struct GeneratorClipSpec {
  LayerSizingMode default_sizing_mode = LayerSizingMode::fit_canvas;
  PortIndex output_count = 1;

  bool operator==(const GeneratorClipSpec&) const noexcept = default;
};

struct SequenceSpec {
  // 不可变时间线快照：随 SequenceSpecSnapshot 跨线程共享，杜绝裸指针悬空。
  std::shared_ptr<const Timeline> timeline;
  std::uint32_t canvas_width = 1280;
  std::uint32_t canvas_height = 720;
  // 草稿逻辑画布尺寸（0 表示回退到 canvas_width/canvas_height；复合片段为 0 时继承父序列）。
  std::uint32_t logical_canvas_width = 0;
  std::uint32_t logical_canvas_height = 0;
  // 按 ClipId 附加的单片段滤镜列表。
  std::unordered_map<ClipId, std::vector<ClipEffectSpec>> clip_effects;
  // 按 ClipId 附加的 0 输入生成器规格（默认 sizing_mode 与输出端口数）。
  std::unordered_map<ClipId, GeneratorClipSpec> generator_clips;
  // 按 ClipId 绑定的复合片段子序列（存在该项则视为 Compound Clip，递归编译）。
  std::unordered_map<ClipId, std::shared_ptr<const SequenceSpec>> compound_clips;
  // 按 TrackId 附加的轨道修饰（调节层 / 跨轨遮罩 / 转场模式与额外转场素材）。
  std::unordered_map<TrackId, TrackModifierSpec> track_modifiers;
};

// 不可变序列拓扑快照：慢变拓扑（时间线/画布/滤镜/轨道修饰/复合片段）打包为只读快照，
// 跨线程安全共享给渲染与预热；每帧快变的 EffectParams 单独传入，不污染拓扑快照。
using SequenceSpecSnapshot = std::shared_ptr<const SequenceSpec>;

// ---- 纯函数规划、校验、Dry-Run 依赖提取与诊断打印 -------------------------

// 纯函数：按 pts 为整条序列构建精确的本帧微 DAG（仅含活跃节点，零重资源）。
// effect_params 为可选的每帧实时变换覆盖表（不影响拓扑结构）。
YACUT_API RenderPlan build_render_plan(const SequenceSpec& spec, Timestamp pts,
                                       const EffectParams* effect_params = nullptr);

// Dry-Run 依赖提取：扫出 plan 中全部 ClipDecodeOp（穿透复合片段嵌套、转场与跨轨遮罩）。
YACUT_API std::vector<ClipDecodeOp> extract_decode_targets(const RenderPlan& plan);

// 校验 RenderPlan 的 DAG 不变量（严格拓扑序、输入端口不越界、root 有效）。
YACUT_API bool validate_render_plan(const RenderPlan& plan) noexcept;

// 生成可读的微图转储文本（用于日志排查与单测诊断）。
YACUT_API std::string dump_render_plan(const RenderPlan& plan);

// 带区间模板缓存的规划器：基于不可变 SequenceSpecSnapshot 判定同代同区间，
// 复用节点拓扑并原地更新时间戳、转场进度与每帧 EffectParams（杜绝裸指针悬空与 ABA 复用）。
class YACUT_API CachedRenderPlanBuilder {
 public:
  RenderPlan build(const SequenceSpecSnapshot& spec, Timestamp pts,
                   const EffectParams* effect_params = nullptr);

  void invalidate() noexcept {
    has_cache_ = false;
    cached_spec_.reset();
  }

  std::uint64_t cache_hits() const noexcept { return cache_hits_; }
  std::uint64_t cache_misses() const noexcept { return cache_misses_; }

 private:
  struct CachedDecodeBinding {
    NodeId node_id = kInvalidNodeId;
    Clip clip{};
  };
  struct CachedTextBinding {
    NodeId node_id = kInvalidNodeId;
    Clip clip{};
  };
  struct CachedGeneratorBinding {
    NodeId node_id = kInvalidNodeId;
    Clip clip{};
    double canvas_scale = 1.0;
    LayerSizingMode default_sizing_mode = LayerSizingMode::fit_canvas;
  };
  struct CachedTransitionBinding {
    NodeId node_id = kInvalidNodeId;
    Timestamp start{0};
    Timestamp end{0};
  };
  struct CachedEffectBinding {
    NodeId node_id = kInvalidNodeId;
    // 有值表示单片段滤镜（按 warp(clip, pts) 更新 local_ts）；空值表示调节层滤镜（直接用 pts）。
    std::optional<Clip> clip;
    Timestamp adj_start{0};
    Timestamp adj_end{0};
  };

  bool has_cache_ = false;
  std::weak_ptr<const SequenceSpec> cached_spec_;
  bool cached_has_compound_ = false;
  RenderPlan cached_plan_;
  std::vector<CachedDecodeBinding> decode_bindings_;
  std::vector<CachedTextBinding> text_bindings_;
  std::vector<CachedGeneratorBinding> generator_bindings_;
  std::vector<CachedTransitionBinding> transition_bindings_;
  std::vector<CachedEffectBinding> effect_bindings_;
  std::uint64_t cache_hits_ = 0;
  std::uint64_t cache_misses_ = 0;
};

}  // namespace yacut::core
