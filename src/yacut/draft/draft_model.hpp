// Copyright (c) 2026 Jiang Huan. All rights reserved.
// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial

#pragma once

// 草稿结构化内存文档模型（纯 C++ 值语义，零 JSON / FFmpeg / OS SDK 依赖）。
//
// 设计原则：
// 1. 按触发代价物理分为三段不可变值块：
//    - L3 DraftMediaSpec（canvas / assets）：重资源层；
//    - L2 DraftTopology（tracks / clips）：时间线拓扑骨架层；
//    - L1 DraftParams（轨道与片段参数）：热更参数层；
// 2. 常驻模型永远保存「已归一化的确定值」，不用 optional 表达“未指定”：
//    - DraftParams 仅保存非默认条目（set_* 自动 canonical 裁剪默认值），确保
//      “省略字段”与“显式写默认值”在 operator== 下严格等价，零假 diff；
//    - 只读查询 track_params() / clip_params() 永远返回确定引用，下游零判空。
// 3. DraftDocument 持有三段 shared_ptr<const ...> 快照，支持 O(1) 指针短路判级与
//    低开销结构共享（为后续增量热更新与 Undo/Redo 提供基础）。

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "yacut/core/animation/anim_track.hpp"
#include "yacut/core/runtime/render_plan.hpp"
#include "yacut/core/timeline/timeline.hpp"
#include "yacut/core/video_types.hpp"

namespace yacut::draft {

enum class TrackKind : std::uint8_t { video = 0, audio, subtitle };

enum class ClipKind : std::uint8_t { video = 0, image, audio, text, adjustment, generator };

enum class AssetKind : std::uint8_t {
  media = 0,
  font,
  subtitle,
  vector,         // 外部 .svg/.lot/.json 或免落盘内联 "svg": "<svg ...>"
  inline_effect,  // 草稿内联单 JSON .yafx 组件（generator / filter / transition）
};

enum class DraftInlineEffectKind : std::uint8_t {
  generator = 0,
  filter = 1,
  transition = 2,
};

enum class TextAlign : std::uint8_t { left = 0, center, right };

enum class TextWrapMode : std::uint8_t { auto_wrap = 0, no_wrap, balanced };

enum class TextOverflow : std::uint8_t { visible = 0, clip, shrink_to_fit };

enum class TextDirection : std::uint8_t { auto_dir = 0, ltr, rtl };

enum class TextWritingMode : std::uint8_t { horizontal_tb = 0, vertical_rl };

enum class TextBackgroundMode : std::uint8_t { block = 0, per_line };

enum class SubtitleAnchorPreset : std::uint8_t {
  bottom_center = 0,
  bottom_left,
  bottom_right,
  top_center,
  top_left,
  top_right,
  middle_center,
  middle_left,
  middle_right,
};

enum class TextAnimatorUnit : std::uint8_t { grapheme = 0, word, line };

enum class TextAnimatorOrderSpace : std::uint8_t { logical = 0, visual };

enum class TextAnimatorScope : std::uint8_t { text = 0, line };

enum class TextAnimatorPhase : std::uint8_t { in = 0, out, range, loop };

enum class TextAnimatorOrder : std::uint8_t { forward = 0, reverse, center_out, random };

inline constexpr std::size_t kMaxSpanEffectOutlets = 16;

// 声明式转场展开模式（L2）：
// - handle: 借用源素材余量向剪辑点前后展开，不改变总时长与后续片段位置；
// - ripple: 不借用余量，后继片段整体左移 duration_ms 缩短总时长。
enum class TransitionLayout : std::uint8_t { handle = 0, ripple };

// ---- L3：画布与素材表（重资源层） ----------------------------------------

struct DraftCanvas {
  std::uint32_t width = 0;
  std::uint32_t height = 0;

  bool operator==(const DraftCanvas&) const noexcept = default;
};

// 素材级输入色彩变换（IDT）描述：草稿层不耦合厂商 Preset，
// 仅显式声明 .cube 3D LUT 相对路径及可选的输出传递函数 / 色域（决定烘焙时是否补转线性与色域矩阵）。
struct DraftAssetIdt {
  std::string lut_path;
  core::TransferFunction output_transfer = core::TransferFunction::unspecified;
  core::ColorPrimaries output_primaries = core::ColorPrimaries::unspecified;

  bool operator==(const DraftAssetIdt&) const noexcept = default;
};

// 素材级纯元数据色彩覆盖：用于修正容器缺失或错误的 nclx 色彩标签（无需 .cube 文件）。
struct DraftAssetColorOverride {
  core::ColorPrimaries primaries = core::ColorPrimaries::unspecified;
  core::TransferFunction transfer = core::TransferFunction::unspecified;
  core::MatrixCoefficients matrix = core::MatrixCoefficients::unspecified;
  core::ColorRange range = core::ColorRange::unspecified;

  bool empty() const noexcept {
    return primaries == core::ColorPrimaries::unspecified &&
           transfer == core::TransferFunction::unspecified &&
           matrix == core::MatrixCoefficients::unspecified &&
           range == core::ColorRange::unspecified;
  }
  bool operator==(const DraftAssetColorOverride&) const noexcept = default;
};

struct DraftViewBox {
  std::uint32_t width = 0;
  std::uint32_t height = 0;

  bool valid() const noexcept { return width > 0U && height > 0U; }
  bool operator==(const DraftViewBox&) const noexcept = default;
};

struct DraftInlineParamDecl {
  std::string name;
  core::AnimValueType type = core::AnimValueType::f64;
  bool is_json = false;  // JSON 写 "type": "json" 时置 true（底层 default_value 存规范化 JSON 字符串）
  core::EvaluatedValue default_value = 0.0;
  std::optional<double> min_value;
  std::optional<double> max_value;
  bool animatable = true;

  // NOLINTNEXTLINE(bugprone-exception-escape) — std::variant::operator== is not noexcept
  bool operator==(const DraftInlineParamDecl&) const noexcept = default;
};

struct DraftInlineTextureDecl {
  std::uint32_t binding = 1;
  std::string name;
  std::string source = "input_a";  // "input_a" | "input_b" | "package_asset" | "prev_pass" | "builtin"
  std::string path;
  std::string color_mode = "working_color";  // "data" | "working_color"
  std::string filter = "linear";             // "linear" | "nearest"
  std::string address = "clamp_to_edge";     // "clamp_to_edge" | "repeat" | "mirrored_repeat"

  bool operator==(const DraftInlineTextureDecl&) const noexcept = default;
};

struct DraftInlineShaderDecl {
  std::string glsl;
  std::string entry_point = "frag_main";
  std::vector<DraftInlineTextureDecl> textures;
  bool has_explicit_textures = false;
  std::map<std::string, std::string> uniform_map;

  bool operator==(const DraftInlineShaderDecl&) const noexcept = default;
};

struct DraftInlineEffect {
  DraftInlineEffectKind effect_kind = DraftInlineEffectKind::generator;
  std::optional<DraftViewBox> view_box = std::nullopt;
  // [top, right, bottom, left]，全 0 表示无外扩（JSON 支持单数字 n 或 4 元素数组）。
  std::array<double, 4> bounds_padding{0.0, 0.0, 0.0, 0.0};
  std::vector<std::string> outputs{"final"};
  std::vector<DraftInlineParamDecl> params;
  std::string glsl;
  std::string entry_point = "frag_main";
  std::string entry_shader;  // 多 Pass 指向 shaders[entry_shader]
  std::map<std::string, DraftInlineShaderDecl> shaders;
  std::string lua;
  std::string lua_function = "eval";
  std::map<std::string, std::string> svgs;
  std::vector<DraftInlineTextureDecl> textures;
  bool has_explicit_textures = false;
  std::map<std::string, std::string> uniform_map;

  // NOLINTNEXTLINE(bugprone-exception-escape) — std::variant::operator== is not noexcept
  bool operator==(const DraftInlineEffect&) const noexcept = default;
};

struct DraftAsset {
  std::string id;
  // 草稿内相对 POSIX 路径（不绑定本机 resource_root，便于跨机序列化与精确比对）。
  std::string path;
  std::optional<DraftAssetIdt> idt = std::nullopt;
  std::optional<DraftAssetColorOverride> color_override = std::nullopt;
  // 素材角色：默认 media；font 表示工程内字体文件；subtitle 表示外部字幕引用；
  // vector 表示矢量/Lottie 素材（外部路径或内联 svg）；inline_effect 表示内联特效包。
  AssetKind kind = AssetKind::media;
  // 仅 kind == AssetKind::font 时可选声明逻辑字体族名、.ttc/.otc 字面索引与授权自声明。
  std::string font_family{};
  std::uint32_t face_index = 0;
  bool license_ack = false;
  // 仅 kind == AssetKind::subtitle 时可选声明 BCP-47 语言标签（如 "zh-Hans" / "en"）。
  std::string language{};
  // 仅 kind == AssetKind::vector 时可选：免落盘内联 SVG XML 字符串与可选显式固有画框。
  std::string inline_svg{};
  std::optional<DraftViewBox> view_box = std::nullopt;
  // 仅 kind == AssetKind::inline_effect 时必填：单文件内联特效组件定义。
  std::optional<DraftInlineEffect> inline_effect = std::nullopt;

  // NOLINTNEXTLINE(bugprone-exception-escape) — std::variant::operator== is not noexcept
  bool operator==(const DraftAsset&) const noexcept = default;
};

struct DraftMediaSpec {
  DraftCanvas canvas;
  // 按 asset_id 有序的素材字典（与输入顺序无关，消除乱序导致的 L3 假 diff）。
  std::map<std::string, DraftAsset> assets;

  bool operator==(const DraftMediaSpec&) const noexcept = default;
};

// ---- L2：轨道与片段拓扑骨架 ----------------------------------------------

struct DraftClipEffect {
  std::string id;
  // 对应 L3 assets{} 的 .yafx 素材 ID 或通过 EffectPackageRegistry 注册的逻辑 package_id。
  std::string asset_id;
  // 可选 UTF-32 码点区间 [start, end)：空表示整段特效；非空表示局部 span 特效（归属 L2 拓扑）。
  std::optional<std::uint32_t> start = std::nullopt;
  std::optional<std::uint32_t> end = std::nullopt;

  bool is_local_span() const noexcept { return start.has_value() && end.has_value(); }

  bool operator==(const DraftClipEffect&) const noexcept = default;
};

// 词级时间戳条目（归属 L2 文本/字幕片段）：片段局部毫秒，支持可选 UTF-32 码点区间。
struct DraftSubtitleWord {
  std::string text;
  std::int64_t start_ms = 0;
  std::int64_t end_ms = 0;
  std::optional<std::uint32_t> start = std::nullopt;
  std::optional<std::uint32_t> end = std::nullopt;
  std::optional<double> confidence = std::nullopt;
  std::string speaker_id{};

  bool operator==(const DraftSubtitleWord&) const noexcept = default;
};

struct DraftClip {
  std::string id;
  ClipKind kind = ClipKind::video;
  std::string asset_id;
  std::uint32_t layer = 0;
  // 绝对时间线窗口 [timeline_start_ms, timeline_end_ms)（毫秒）。
  std::int64_t timeline_start_ms = 0;
  std::int64_t timeline_end_ms = 0;
  // 方案 B：仅保存源起点（毫秒），image 恒为 0；源另一端由 (end - start) * speed 推导。
  std::int64_t source_in_ms = 0;
  double speed = 1.0;
  bool preserve_pitch = true;
  bool reversed = false;
  // 音画分离开关（仅 video 片段有效）：置 false 时视频片段不产生伴随音频。
  bool has_audio = true;
  // 片段级视觉特效算子链（按声明顺序串联执行，仅 video 轨片段有效）。
  std::vector<DraftClipEffect> effects;
  // 仅 ClipKind::text 有效：内联 UTF-8 文本内容、可选字体引用与词级时间戳。
  std::string text{};
  std::string font_asset_id{};
  std::string font_family{};
  std::vector<DraftSubtitleWord> words{};

  bool operator==(const DraftClip&) const noexcept = default;
};

struct DraftTransition {
  std::string id;
  std::string from_clip;
  std::string to_clip;
  // 对应 L3 assets{} 的素材 ID 或通过 EffectPackageRegistry 注册的逻辑 package_id；
  // 引用 L3 assets{} 中的外部 .yafx 包 ID 或已注册逻辑 package_id；为空或无有效包时执行硬切兜底。
  std::string asset_id;
  std::int64_t duration_ms = 0;
  // 原始剪辑点在转场窗口内的比例 ∈ [0.0, 1.0]（仅 handle 模式生效：0.5 居中，1.0 前置，0.0 后置）。
  double alignment = 0.5;
  TransitionLayout layout = TransitionLayout::handle;
  // handle 模式外推超出源素材边界时的解码越界策略（转场默认 freeze_edge 以支持任意时长）。
  core::EdgeOverflowPolicy overflow = core::EdgeOverflowPolicy::freeze_edge;

  bool operator==(const DraftTransition&) const noexcept = default;
};

struct DraftTrackMatte {
  std::string track_id;        // 模式 A：引用另一条 video 轨道的主输出或指定端口
  std::string from_effect_id;  // 模式 B：直接引用某条特效实例（clip.effects[] 等）的指定输出端口
  core::MaskMode mode = core::MaskMode::alpha;
  core::PortIndex port = 0;    // 数值端口索引（当未指定 port_name 或已静态解析时生效）
  std::string port_name;       // 可选命名端口（如 "mask"；JSON 中 "port": "mask" 自动存入此字段）

  bool operator==(const DraftTrackMatte&) const noexcept = default;
};

struct DraftTrack {
  std::string id;
  TrackKind kind = TrackKind::video;
  // 按 (timeline_start_ms, timeline_end_ms, id) 规范排序，消除同轨片段乱序导致的 L2 假 diff。
  std::vector<DraftClip> clips;
  // 仅视频轨有效；按 (from_clip, to_clip, id) 规范排序，消除乱序导致的 L2 假 diff。
  std::vector<DraftTransition> transitions;
  // 仅 TrackKind::video 有效：跨轨遮罩引用、辅助隐身遮罩轨标志、调节层标志与轨道级特效链。
  std::optional<DraftTrackMatte> matte = std::nullopt;
  bool is_guide = false;
  bool is_adjustment = false;
  std::vector<DraftClipEffect> effects{};
  // 仅 TrackKind::subtitle 有效：BCP-47 语言标签、外部字幕素材 ID、轨道标志与时间同步偏移。
  std::string language{};
  std::string asset_id{};
  bool is_default = false;
  bool forced = false;
  bool sdh = false;
  std::int64_t offset_ms = 0;
  std::int64_t source_in_ms = 0;

  void normalize_clips() {
    std::sort(clips.begin(), clips.end(), [](const DraftClip& lhs, const DraftClip& rhs) {
      if (lhs.timeline_start_ms != rhs.timeline_start_ms) {
        return lhs.timeline_start_ms < rhs.timeline_start_ms;
      }
      if (lhs.timeline_end_ms != rhs.timeline_end_ms) {
        return lhs.timeline_end_ms < rhs.timeline_end_ms;
      }
      return lhs.id < rhs.id;
    });
  }

  void normalize_transitions() {
    std::sort(transitions.begin(), transitions.end(),
              [](const DraftTransition& lhs, const DraftTransition& rhs) {
                if (lhs.from_clip != rhs.from_clip) {
                  return lhs.from_clip < rhs.from_clip;
                }
                if (lhs.to_clip != rhs.to_clip) {
                  return lhs.to_clip < rhs.to_clip;
                }
                return lhs.id < rhs.id;
              });
  }

  bool operator==(const DraftTrack&) const noexcept = default;
};

struct DraftTopology {
  // tracks[] 原顺序即界面回显顺序。
  std::vector<DraftTrack> tracks;

  bool operator==(const DraftTopology&) const noexcept = default;
};

// ---- L1：归一化热更参数表 ------------------------------------------------

struct DraftTransform {
  core::AnimTrack<double> scale_x{1.0};
  core::AnimTrack<double> scale_y{1.0};
  // 归一化画布坐标（编译期乘以 canvas.width / canvas.height 转为像素制 AnimatedLayerTransform）。
  core::AnimTrack<double> translate_x{0.0};
  core::AnimTrack<double> translate_y{0.0};
  // 顺时针旋转角度（度）与归一化源画面锚点 [0, 1]（默认中心 0.5）。
  core::AnimTrack<double> rotation_deg{0.0};
  core::AnimTrack<double> anchor_x{0.5};
  core::AnimTrack<double> anchor_y{0.5};
  bool flip_x = false;
  bool flip_y = false;

  bool operator==(const DraftTransform&) const noexcept = default;
};

// L1 声明式逐字/逐词/逐行序列动画参数（§9.2）。
struct TextAnimator {
  std::string preset{};
  TextAnimatorUnit unit = TextAnimatorUnit::grapheme;
  TextAnimatorOrderSpace order_space = TextAnimatorOrderSpace::logical;
  TextAnimatorScope scope = TextAnimatorScope::text;
  TextAnimatorPhase phase = TextAnimatorPhase::in;
  TextAnimatorOrder order = TextAnimatorOrder::forward;
  std::int64_t duration_ms = 500;
  std::int64_t delay_ms = 0;
  std::int64_t start_ms = 0;
  std::int64_t end_ms = 0;
  std::int64_t period_ms = 1000;
  double overlap = 0.5;
  core::EasingKind easing = core::EasingKind::ease_out;
  std::array<double, 4> ease = {0.0, 0.0, 1.0, 1.0};
  std::uint64_t seed = 0;
  double offset_x = 0.0;
  double offset_y = 0.0;
  double scale_x = 1.0;
  double scale_y = 1.0;
  double rotation_deg = 0.0;
  double opacity = 1.0;
  double tracking_offset = 0.0;
  std::string color{};

  bool operator==(const TextAnimator&) const noexcept = default;
};

// L1 富文本局部纯样式覆写（0-based UTF-32 码点半开区间 [start, end)，逐字段稀疏合并）。
struct TextSpan {
  std::uint32_t start = 0;
  std::uint32_t end = 0;
  std::optional<std::string> font_asset_id = std::nullopt;
  std::optional<std::string> font_family = std::nullopt;
  std::optional<std::uint16_t> font_weight = std::nullopt;
  std::optional<bool> italic = std::nullopt;
  std::optional<bool> underline = std::nullopt;
  std::optional<bool> strikethrough = std::nullopt;
  std::optional<double> font_size = std::nullopt;
  std::optional<double> font_size_scale = std::nullopt;
  std::optional<std::string> color = std::nullopt;
  std::optional<std::string> stroke_color = std::nullopt;
  std::optional<double> stroke_width = std::nullopt;
  std::optional<std::string> background_color = std::nullopt;
  std::optional<double> baseline_offset = std::nullopt;

  bool operator==(const TextSpan&) const noexcept = default;
};

// L1 字幕轨九宫格锚点与安全区定位参数（§8.2）。
struct SubtitlePositionParams {
  SubtitleAnchorPreset anchor_preset = SubtitleAnchorPreset::bottom_center;
  double margin_x = 0.08;
  double margin_y = 0.08;
  double offset_x = 0.0;
  double offset_y = 0.0;

  bool operator==(const SubtitlePositionParams&) const noexcept = default;
};

// L1 轨道级确定值文本/字幕样式参数（省略字段与引擎默认值严格等价，支持零假 diff）。
struct TextStyleParams {
  std::string text{};
  std::string font_asset_id{};
  std::string font_family{};
  core::AnimTrack<double> font_size{48.0};
  std::uint16_t font_weight = 400;
  bool italic = false;
  bool underline = false;
  bool strikethrough = false;
  double line_height = 1.2;
  double letter_spacing = 0.0;
  TextAlign align = TextAlign::center;
  TextWrapMode wrap_mode = TextWrapMode::auto_wrap;
  std::uint32_t max_lines = 0;
  TextOverflow overflow = TextOverflow::visible;
  double min_font_size = 8.0;
  TextDirection direction = TextDirection::auto_dir;
  TextWritingMode writing_mode = TextWritingMode::horizontal_tb;
  double box_width = 0.0;
  double box_height = 0.0;
  std::string color = "#FFFFFFFF";
  std::string stroke_color = "#000000FF";
  double stroke_width = 0.0;
  std::string shadow_color = "#00000080";
  double shadow_offset_x = 0.0;
  double shadow_offset_y = 0.0;
  double shadow_blur = 0.0;
  std::string background_color{};
  double background_radius = 0.0;
  double background_padding_x = 0.0;
  double background_padding_y = 0.0;
  TextBackgroundMode background_mode = TextBackgroundMode::block;
  double reference_white_nits = 203.0;
  std::vector<TextAnimator> animators{};

  bool operator==(const TextStyleParams&) const noexcept = default;
};

// L1 片段级稀疏样式覆写（全 nullopt 等价于空覆写，保留 Canonical 裁剪与三层样式级联语义）。
struct TextStyleOverride {
  std::optional<std::string> text = std::nullopt;
  std::optional<std::string> font_asset_id = std::nullopt;
  std::optional<std::string> font_family = std::nullopt;
  std::optional<core::AnimTrack<double>> font_size = std::nullopt;
  std::optional<std::uint16_t> font_weight = std::nullopt;
  std::optional<bool> italic = std::nullopt;
  std::optional<bool> underline = std::nullopt;
  std::optional<bool> strikethrough = std::nullopt;
  std::optional<double> line_height = std::nullopt;
  std::optional<double> letter_spacing = std::nullopt;
  std::optional<TextAlign> align = std::nullopt;
  std::optional<TextWrapMode> wrap_mode = std::nullopt;
  std::optional<std::uint32_t> max_lines = std::nullopt;
  std::optional<TextOverflow> overflow = std::nullopt;
  std::optional<double> min_font_size = std::nullopt;
  std::optional<TextDirection> direction = std::nullopt;
  std::optional<TextWritingMode> writing_mode = std::nullopt;
  std::optional<double> box_width = std::nullopt;
  std::optional<double> box_height = std::nullopt;
  std::optional<std::string> color = std::nullopt;
  std::optional<std::string> stroke_color = std::nullopt;
  std::optional<double> stroke_width = std::nullopt;
  std::optional<std::string> shadow_color = std::nullopt;
  std::optional<double> shadow_offset_x = std::nullopt;
  std::optional<double> shadow_offset_y = std::nullopt;
  std::optional<double> shadow_blur = std::nullopt;
  std::optional<std::string> background_color = std::nullopt;
  std::optional<double> background_radius = std::nullopt;
  std::optional<double> background_padding_x = std::nullopt;
  std::optional<double> background_padding_y = std::nullopt;
  std::optional<TextBackgroundMode> background_mode = std::nullopt;
  std::optional<double> reference_white_nits = std::nullopt;
  std::vector<TextSpan> spans{};
  std::vector<TextAnimator> animators{};

  bool empty() const noexcept { return *this == TextStyleOverride{}; }
  bool operator==(const TextStyleOverride&) const noexcept = default;
};

// 按 §8.2 优先级合入：引擎默认 -> L1 轨道样式 -> L2 片段内联声明 -> L1 片段稀疏覆写。
inline TextStyleParams resolve_text_style(const TextStyleParams& track_style,
                                          const DraftClip* clip,
                                          const TextStyleOverride& clip_override) {
  TextStyleParams out = track_style;
  if (clip != nullptr) {
    if (!clip->text.empty()) out.text = clip->text;
    if (!clip->font_asset_id.empty()) out.font_asset_id = clip->font_asset_id;
    if (!clip->font_family.empty()) out.font_family = clip->font_family;
  }
  auto apply = [](auto& dst, const auto& opt) {
    if (opt.has_value()) dst = *opt;
  };
  apply(out.text, clip_override.text);
  apply(out.font_asset_id, clip_override.font_asset_id);
  apply(out.font_family, clip_override.font_family);
  apply(out.font_size, clip_override.font_size);
  apply(out.font_weight, clip_override.font_weight);
  apply(out.italic, clip_override.italic);
  apply(out.underline, clip_override.underline);
  apply(out.strikethrough, clip_override.strikethrough);
  apply(out.line_height, clip_override.line_height);
  apply(out.letter_spacing, clip_override.letter_spacing);
  apply(out.align, clip_override.align);
  apply(out.wrap_mode, clip_override.wrap_mode);
  apply(out.max_lines, clip_override.max_lines);
  apply(out.overflow, clip_override.overflow);
  apply(out.min_font_size, clip_override.min_font_size);
  apply(out.direction, clip_override.direction);
  apply(out.writing_mode, clip_override.writing_mode);
  apply(out.box_width, clip_override.box_width);
  apply(out.box_height, clip_override.box_height);
  apply(out.color, clip_override.color);
  apply(out.stroke_color, clip_override.stroke_color);
  apply(out.stroke_width, clip_override.stroke_width);
  apply(out.shadow_color, clip_override.shadow_color);
  apply(out.shadow_offset_x, clip_override.shadow_offset_x);
  apply(out.shadow_offset_y, clip_override.shadow_offset_y);
  apply(out.shadow_blur, clip_override.shadow_blur);
  apply(out.background_color, clip_override.background_color);
  apply(out.background_radius, clip_override.background_radius);
  apply(out.background_padding_x, clip_override.background_padding_x);
  apply(out.background_padding_y, clip_override.background_padding_y);
  apply(out.background_mode, clip_override.background_mode);
  apply(out.reference_white_nits, clip_override.reference_white_nits);
  if (!clip_override.animators.empty()) {
    out.animators = clip_override.animators;
  }
  return out;
}

struct DraftTrackParams {
  core::AnimTrack<double> volume{1.0};
  bool mute = false;
  TextStyleParams text_style{};
  SubtitlePositionParams subtitle_position{};

  bool operator==(const DraftTrackParams&) const noexcept = default;
};

struct DraftVectorNodeStyle {
  std::optional<core::AnimTrack<core::ColorRGBA>> fill = std::nullopt;
  std::optional<core::AnimTrack<core::ColorRGBA>> stroke = std::nullopt;
  std::optional<core::AnimTrack<double>> stroke_width = std::nullopt;
  std::optional<core::AnimTrack<double>> opacity = std::nullopt;
  std::optional<bool> visible = std::nullopt;

  bool empty() const noexcept { return *this == DraftVectorNodeStyle{}; }
  bool operator==(const DraftVectorNodeStyle&) const noexcept = default;
};

struct DraftVectorStyle {
  core::AnimTrack<double> trim_start{0.0};
  core::AnimTrack<double> trim_end{1.0};
  core::AnimTrack<double> trim_offset{0.0};
  DraftVectorNodeStyle global{};
  // 键规范化为带前导 '#'（如 "#arrow"）。
  std::map<std::string, DraftVectorNodeStyle> overrides{};

  void canonicalize() {
    std::map<std::string, DraftVectorNodeStyle> cleaned;
    for (auto& [raw_key, node_style] : overrides) {
      if (raw_key.empty() || node_style.empty()) {
        continue;
      }
      std::string norm_key = (raw_key[0] == '#') ? raw_key : ("#" + raw_key);
      if (norm_key.size() <= 1U) {
        continue;
      }
      cleaned.insert_or_assign(std::move(norm_key), std::move(node_style));
    }
    overrides = std::move(cleaned);
  }

  bool empty() const noexcept { return *this == DraftVectorStyle{}; }
  bool operator==(const DraftVectorStyle&) const noexcept = default;
};

struct DraftClipParams {
  DraftTransform transform{};
  core::AnimTrack<double> opacity{1.0};
  core::AnimTrack<double> crop_left{0.0};
  core::AnimTrack<double> crop_top{0.0};
  core::AnimTrack<double> crop_right{0.0};
  core::AnimTrack<double> crop_bottom{0.0};
  core::BlendMode blend_mode = core::BlendMode::source_over;
  std::optional<core::LayerSizingMode> sizing_mode = std::nullopt;
  core::AnimTrack<double> volume{1.0};
  bool mute = false;
  std::int64_t fade_in_ms = 0;
  std::int64_t fade_out_ms = 0;
  // 仅 ClipKind::text 有效：L1 片段级稀疏文本/字幕样式覆写。
  TextStyleOverride text_style{};
  // 仅 ClipKind::generator（或矢量贴纸）有效：L1 声明式 SVG 样式与生成器业务参数。
  DraftVectorStyle vector_style{};
  std::map<std::string, core::AnimValue> args{};
  std::set<std::string> json_arg_keys{};

  // NOLINTNEXTLINE(bugprone-exception-escape) — std::variant::operator== is not noexcept
  bool operator==(const DraftClipParams&) const noexcept = default;
};

struct DraftEffectParams {
  bool bypass = false;
  std::map<std::string, core::AnimValue> args;
  std::set<std::string> json_arg_keys{};

  // NOLINTNEXTLINE(bugprone-exception-escape) — std::variant::operator== is not noexcept
  bool operator==(const DraftEffectParams&) const noexcept = default;
};

struct DraftParams {
  // 键为 track_id；仅保存与默认值不同的条目（canonical 规范化）。
  std::map<std::string, DraftTrackParams> tracks;
  // 键为 (track_id, clip_id)，与 DraftIdRegistry 的同轨唯一、跨轨隔离约定一致。
  std::map<std::pair<std::string, std::string>, DraftClipParams> clips;
  // 键为转场/特效实例 ID（如 "tr_1"）；仅保存与默认值不同的条目（canonical 规范化）。
  std::map<std::string, DraftEffectParams> effects;

  const DraftTrackParams& track_params(const std::string& track_id) const {
    static const DraftTrackParams kDefault{};
    const auto it = tracks.find(track_id);
    return it == tracks.end() ? kDefault : it->second;
  }

  const DraftClipParams& clip_params(const std::string& track_id,
                                     const std::string& clip_id) const {
    static const DraftClipParams kDefault{};
    const auto it = clips.find(std::make_pair(track_id, clip_id));
    return it == clips.end() ? kDefault : it->second;
  }

  const DraftEffectParams& effect_params(const std::string& effect_id) const {
    static const DraftEffectParams kDefault{};
    const auto it = effects.find(effect_id);
    return it == effects.end() ? kDefault : it->second;
  }

  // Canonical 写入：若值等于默认参数则移除该键，避免假 diff。
  void set_track_params(std::string track_id, const DraftTrackParams& value) {
    if (value == DraftTrackParams{}) {
      tracks.erase(track_id);
      return;
    }
    tracks.insert_or_assign(std::move(track_id), value);
  }

  void set_clip_params(std::string track_id, std::string clip_id, DraftClipParams value) {
    value.vector_style.canonicalize();
    for (auto it = value.json_arg_keys.begin(); it != value.json_arg_keys.end();) {
      if (value.args.find(*it) == value.args.end()) {
        it = value.json_arg_keys.erase(it);
      } else {
        ++it;
      }
    }
    auto key = std::make_pair(std::move(track_id), std::move(clip_id));
    if (value == DraftClipParams{}) {
      clips.erase(key);
      return;
    }
    clips.insert_or_assign(std::move(key), std::move(value));
  }

  void set_effect_params(std::string effect_id, DraftEffectParams value) {
    for (auto it = value.json_arg_keys.begin(); it != value.json_arg_keys.end();) {
      if (value.args.find(*it) == value.args.end()) {
        it = value.json_arg_keys.erase(it);
      } else {
        ++it;
      }
    }
    if (value == DraftEffectParams{}) {
      effects.erase(effect_id);
      return;
    }
    effects.insert_or_assign(std::move(effect_id), std::move(value));
  }

  bool operator==(const DraftParams&) const noexcept = default;
};

// ---- 不可变三段式根文档与变更层级判定 ------------------------------------

enum class DraftChangeLevel : std::uint8_t {
  none = 0,
  l1_params,    // 仅 params 变化
  l2_topology,  // tracks 拓扑变化（media 未变）
  l3_media,     // canvas 或 assets 变化
};

struct DraftDocument {
  std::uint32_t version = 1;
  std::shared_ptr<const DraftMediaSpec> media = std::make_shared<DraftMediaSpec>();
  std::shared_ptr<const DraftTopology> topology = std::make_shared<DraftTopology>();
  std::shared_ptr<const DraftParams> params = std::make_shared<DraftParams>();

  bool operator==(const DraftDocument& other) const noexcept {
    const auto equal_block = [](const auto& lhs, const auto& rhs) noexcept {
      if (lhs == rhs) {
        return true;
      }
      if (!lhs || !rhs) {
        return false;
      }
      return *lhs == *rhs;
    };
    return version == other.version && equal_block(media, other.media) &&
           equal_block(topology, other.topology) && equal_block(params, other.params);
  }
};

// 精确语义判级：先比较 shared_ptr 指针相等（O(1) 短路），再做归一化值比较。
inline DraftChangeLevel diff_draft_level(const DraftDocument& prev,
                                         const DraftDocument& next) noexcept {
  const auto block_changed = [](const auto& lhs, const auto& rhs) noexcept {
    if (lhs == rhs) {
      return false;
    }
    if (!lhs || !rhs) {
      return true;
    }
    return !(*lhs == *rhs);
  };

  if (block_changed(prev.media, next.media)) {
    return DraftChangeLevel::l3_media;
  }
  if (block_changed(prev.topology, next.topology)) {
    return DraftChangeLevel::l2_topology;
  }
  if (block_changed(prev.params, next.params)) {
    return DraftChangeLevel::l1_params;
  }
  return DraftChangeLevel::none;
}

struct ParseResult {
  DraftDocument document;
  std::vector<std::string> warnings;
};

}  // namespace yacut::draft
