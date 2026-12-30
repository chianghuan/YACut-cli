# 并行执行计划 2（Wave 1 Track B）：草稿 `"type": "generator"`、`inline_effect`、L1 `vector_style` 与 `RenderPlan` 多输出记忆化实现规范

> **状态**：执行规范定稿（Wave 1 并行轨道 B — 归属 `draft-ir-author`）  
> **涵盖里程碑**：Milestone 2（草稿 L3 `inline_effect` / 内联 SVG、L2 `Clip.type = "generator"`、L1 `vector_style` / `args` / 智能 `sizing_mode`、`GeneratorOp` IR）+ Milestone 4 上半部（草稿多端口 `matte` 连线与 `PlanCompiler` `EffectId -> NodeId` 帧内记忆化）  
> **关联文档**：[fframes_and_skia_vector_research.md](./fframes_and_skia_vector_research.md) · [plan_mask_apply_op.md](./plan_mask_apply_op.md) · [plan_lua_vector_dsl_and_canvas_pass.md](./plan_lua_vector_dsl_and_canvas_pass.md) · [plan_editor_generator_and_multi_outlet_e2e.md](./plan_editor_generator_and_multi_outlet_e2e.md) · [draft_v1_design.md](./draft_v1_design.md) · [render_plan_architecture.md](./render_plan_architecture.md)

---

## 1. 任务目标与并行隔离红线（File Ownership）

**核心目标**：
1. 在 Draft v1 L3 `assets{}` 中落地单文件自包含的 **`"kind": "inline_effect"`**（一次覆盖 `generator` / `filter` / `transition` 三类内联 `.yafx` 定义，含 `outputs[]`、`view_box`、`svgs{}`）以及 **`"kind": "vector"`**（支持免外部文件的内联 `"svg": "<svg ...>"` XML 字符串及外部 `.svg` / `.lot` / `.json`）；
2. 在 Draft v1 L2 `tracks[]` 中落地统一 0 输入画面生成源 **`Clip.type = "generator"`**（`ClipKind::generator`，同时 100% 保留既有 `"image"` `.svg` 与 `"video"` `.json` 向后兼容），并扩展 `tracks[].matte` 支持多输出端口命名引用与跨轨特效实例直连 **`{ "from_effect": "fx_matte_1", "port": "mask", "mode": "alpha" }`**（含跨轨 3 色 DFS 环路检测）；
3. 严守 L1 `params` 100% 物理单一事实源：落地 `params.clips.<id>.vector_style`（`trim_start/end/offset` + 全局/`#id` 样式关键帧）、`params.clips.<id>.args`（含面向图表的不可插值结构化 `"json"` 参数无损编解码）及智能默认 `sizing_mode`；
4. 在 `RenderPlan` IR 中新增 0 输入源算子 **`GeneratorOp`**，补齐 **`PlanCompiler` 的 `EffectId -> NodeId` 帧内记忆化表 `compiled_effects_`**（确保多出口算子被主轨与跨轨 `MaskApplyOp` 同时消费时严格收敛至**同一个 `NodeId`**，单帧求值 1 次零拷贝扇出），并完成 `CachedRenderPlanBuilder` L1 原地热刷新。

### Wave 1 双轨并行文件边界契约（严禁越界）

- **本轨道（`draft-ir-author`）独占修改 / 新增范围**：
  - `src/yacut/draft/*`（`draft_model.hpp`、`draft_loader.hpp`、`draft_loader_internal.hpp`、`draft_json_codec.cpp`、`draft_anim_codec.cpp`、`draft_compiler.cpp`、`draft_validator.hpp`、`draft_validator_internal.hpp`、`draft_validator.cpp`、`draft_validator_tracks.cpp`、`draft_validator_params.cpp`）
  - `docs/schema/draft.v1.schema.json`
  - `src/yacut/core/*`（`timeline/timeline.hpp`、`runtime/effect_params.hpp`、`runtime/render_plan.hpp`、`runtime/render_plan.cpp`、`runtime/render_plan_cache.cpp`、`runtime/render_plan_executor.cpp`）
  - `src/yacut/editor/render_node_evaluator.cpp`（**仅限 5 行最小编译桩**：在 `OpDispatcher` 末尾追加 `operator()(const core::GeneratorOp&)` 返回 `no_material()` 及 `executor_for` 分支，确保 `yacut_editor` 在 Wave 1 零改动编译通过；Wave 2 `editor-author` 将其替换为真实 `eval_generator`！）
  - `tests/unit/generator_and_multi_outlet_plan_test.cpp`（新增）
- **严禁触碰（归属 Wave 1 Track A `dsl-author` 或 Wave 2 `editor-author`）**：
  - **严禁修改 `src/yacut/vector/*`、`src/yacut/effect/*`、`src/yacut/CMakeLists.txt`**（注：`yacut_core` 是最底层库，不得 `#include` 任何 `yacut/effect/*` 或 `yacut/vector/*` 头文件！草稿层 `DraftInlineEffect` 采用纯 C++ 值结构定义）；
  - **严禁修改 `core::AnimValueType` 枚举成员**（见 §2.3 结构化 `"json"` 参数零枚举冲突规范，防止触发 `src/yacut/effect/` 中 `switch (AnimValueType)` 的 `-Werror=switch` 编译冲突！）；
  - 除 `render_node_evaluator.cpp` 5 行 visitor 桩外，**严禁修改任何其它 `src/yacut/editor/*` 或 `src/yacut/cli/*` 文件**。
- **唯一共享文件零冲突锚点约定（`tests/CMakeLists.txt`）**：
  - **本轨道（`draft-ir-author`）固定在 `tests/CMakeLists.txt` 第 32 行 `unit/draft_validator_test.cpp` 之后**插入 `unit/generator_and_multi_outlet_plan_test.cpp`；
  - Track A（`dsl-author`）固定在第 56 行 `unit/subtitle_codec_test.cpp` 之后追加测试文件，两处相距 > 20 行，Git 三路合并 **100% 零冲突**。

---

## 2. Draft v1 模型与 JSON 编解码/强校验规格（L3 / L2 / L1 严格分层）

### 2.1 L3 `assets{}`：`inline_effect` 与内联/外部矢量资产（`draft_model.hpp`）

扩展 `AssetKind`：
```cpp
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

  bool operator==(const DraftInlineEffect&) const noexcept = default;
};
```

并在 `DraftAsset` 中新增：
- `std::string inline_svg{};`（当 JSON 资产声明 `"svg": "<svg ...>"` 时填入；若未显式写 `"kind"` 自动推导为 `AssetKind::vector`）；
- `std::optional<DraftViewBox> view_box = std::nullopt;`（支持在 `vector` 资产上显式声明或由 SVG `<svg viewBox="0 0 W H" width="W" height="H">` 轻量提取固有尺寸！实现一层纯 C++ 无第三方依赖的轻量 `<svg` 根标签 `viewBox` / `width` / `height` 数值嗅探函数 `sniff_svg_view_box(std::string_view xml)`，使 `compile_draft()` 在零磁盘 I/O 下即可获知内联 SVG 是否具备固有 `view_box` 以决定默认 `native_size`！对于外部 `.svg` / `.lot` 路径素材，默认具备固有设计框，即智能默认 `native_size`）；
- `std::optional<DraftInlineEffect> inline_effect = std::nullopt;`（当 `"kind": "inline_effect"` 时必填）。
- **`compile_draft` 零磁盘 I/O 规则**：
  - `AssetKind::inline_effect` 与带非空 `inline_svg`（且 `path.empty()`）的 `AssetKind::vector` **不调用** `paths.resolve()` 与 `opener.open()`，直接由 `registry.intern_asset(id)` 分配稳定 `AssetId`，并在 `DraftAssetBinding` 中标记 `is_inline_effect = true` 或 `is_inline_vector = true`；
  - 带 `path` 的 `AssetKind::vector` 解析相对路径（若 `check_asset_files` 开启则校验文件存在），同样无需通过 FFmpeg 容器 `AssetOpener::open()` 探测音视频流，避免纯 FFmpeg `AssetOpener` 误拒 `.svg`/`.lot` 文件！

### 2.2 L2 `tracks[]`：`ClipKind::generator` 与多输出端口 `matte` 连线

1. **新增 `ClipKind::generator`（`"type": "generator"`）**：
   - 仅允许出现在非调节层（`!is_adjustment`）的 `TrackKind::video` 轨道上；
   - `asset` 必填且必须指向已声明的 L3 资产（可为 `AssetKind::inline_effect` 且 `effect_kind == generator`、`AssetKind::vector`、或外部 `.svg` / `.lot` / `.json` / `.yafx` `media` 资产）或逻辑注册特效包 ID；若误绑定了 `AssetKind::inline_effect` 且 `effect_kind != generator`（如把 `"filter"` 挂在 `"generator"` Clip 上，或反过来把 `"generator"` 挂在 `clip.effects[]` / `transitions[]` 上），`draft_validator` 报精确错误码 `MISMATCHED_EFFECT_KIND`！
   - 时间线语义：无需 `"source": {"in": ...}`（可选支持 `"source": {"in": 0}` + `"speed"` / `"reversed"` 供 Lottie 生成器做时间偏移/倍速/倒放，缺省 `source_in = 0, speed = 1.0, reversed = false`），恒无伴随音频（`volume = 0.0F`），下游可正常挂载 `clip.effects[]`（整段滤镜，不支持文本 UTF-32 `[start, end)` span 特效）并可正常参与同轨 `transitions[]`！
   - **100% 向后兼容**：既有草稿中使用 `"type": "image"` 加载 `.svg`、使用 `"type": "video"` 加载 `.json` Lottie 的测试与草稿保持原路径一字不变。

2. **Milestone 4 多输出端口 `DraftTrackMatte` 扩展（`tracks[].matte`）**：
   ```cpp
   struct DraftTrackMatte {
     std::string track_id;        // 模式 A：引用另一条 video 轨道的主输出或指定端口
     std::string from_effect_id;  // 模式 B：直接引用某条特效实例（clip.effects[] 等）的指定输出端口
     core::MaskMode mode = core::MaskMode::alpha;
     core::PortIndex port = 0;    // 数值端口索引（当未指定 port_name 或已静态解析时生效）
     std::string port_name;       // 可选命名端口（如 "mask"；JSON 中 "port": "mask" 自动存入此字段）

     bool operator==(const DraftTrackMatte&) const noexcept = default;
   };
   ```
   - **JSON 语法**：
     - 模式 A（轨道引用）：`{ "track": "v_matte", "mode": "alpha", "port": 1 }` 或 `{ "track": "v_matte", "mode": "alpha", "port": "mask" }`；
     - 模式 B（特效实例直连）：`{ "from_effect": "fx_matte_1", "port": "mask", "mode": "alpha" }`（`track` 与 `from_effect` 二选一互斥；同时出现或均缺失时校验器报 `INVALID_MATTE_FIELD`）；
   - **校验器增强（`draft_validator_tracks.cpp`）**：
     - 在遍历轨道时记录全局 `effect_id -> {owner_track_id, asset_id, json_ptr}` 映射表（同时拦截跨片段/跨轨道的重复 `effect_id`，确保 `from_effect` 全局唯一无歧义！注：若历史草稿存在不同轨同名 clip effect id，仅当被 `from_effect` 引用或同片段内重复时报 error，跨片段重名报 warning 或按全局表索引）；
     - 校验 `from_effect` 必须存在于某条非调节层 `video` 轨道（不可指向自身所在轨道 `owner_track_id == track_id`，否则报 `MATTE_DEPENDENCY_CYCLE`；不可指向 `transitions[]` ID）；
     - 若目标资产是 L3 `inline_effect`：编译期/校验期直接对照 `inline_effect.outputs[]` 校验字符串 `port_name` 存在（不存在报 `UNKNOWN_MATTE_PORT` error，并给出可用端口列表 hint！）或整数 `port < outputs.size()`（越界报 `INVALID_MATTE_PORT` error）；
     - **统一跨轨 3 色 DFS 环路检测**：无论边来自 `matte.track -> target_track` 还是 `matte.from_effect -> owner_track_of(from_effect)`，统一加入 `valid_matte_graph` 执行 3 色 DFS，发现 `A -> B -> A` 环路统一报 `MATTE_DEPENDENCY_CYCLE`！

### 2.3 L1 `params`：`vector_style`、`clips.<id>.args`（含结构化 JSON）与智能 `sizing_mode`

严守 **100% L1 物理单一归属**（若用户在 L2 `clips[]` 上误写 `vector_style`、`args`、`sizing_mode`，`draft_validator_tracks.cpp` 拒绝未知字段并给出精确迁移 hint：`Move '<field>' to '/params/clips/<clip_id>/<field>'`）：

1. **`DraftVectorStyle`（`params.clips.<id>.vector_style`）**：
   ```cpp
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

     bool empty() const noexcept { return *this == DraftVectorStyle{}; }
     bool operator==(const DraftVectorStyle&) const noexcept = default;
   };
   ```
   - JSON 支持颜色字面量 `"#38BDF8"` / `[r, g, b, a]` 或颜色关键帧 `{"type": "rgba", "keyframes": [...]}`（复用 `draft_anim_codec.cpp` 既有 `ColorRGBA` 解析器！）。

2. **`DraftClipParams` 扩展（`draft_model.hpp`）**：
   - `std::optional<core::LayerSizingMode> sizing_mode = std::nullopt;`（JSON `"sizing_mode": "native_size" | "fit_canvas"`；`null` 在 `apply_params_patch` 中重置为 `std::nullopt` 智能默认）；
   - `DraftVectorStyle vector_style{};`（Canonical 裁剪：空 `overrides` 条目自动移除）；
   - `std::map<std::string, core::AnimValue> args{};`（生成器业务参数，时间域为片段局部毫秒 `local_ms`！）；
   - `std::set<std::string> json_arg_keys{};`（同步在 `DraftEffectParams` 中也增加 `std::set<std::string> json_arg_keys{};`）：
     - **零枚举冲突结构化 `"json"` 参数编解码**：
       - 在 `params.clips.<id>.args.<k>` 与 `params.effects.<id>.args.<k>` 中，当值为 `{"type": "json", "value": <any_json>}`（或者是不含 `"keyframes"`/`"type"` 的任意普通 JSON Object `{...}`、以及元素含对象/字符串或长度非 2/3/4 数值向量的结构化 JSON Array `[{...}, ...]`）时：
         - 禁止关键帧插值（若在 `"type": "json"` 内写 `"keyframes"`，校验器报 `NON_ANIMATABLE_JSON_PARAM` error）；
         - 通过 `val.dump()` 生成确定性 UTF-8 JSON 文本，存入 `args[k] = core::AnimTrack<std::string>{ dumped }`，并将 `k` 记录入 `json_arg_keys`；
         - `serialize_draft()` 序列化时：凡 `k` 在 `json_arg_keys` 中，解析该字符串并以 `{"type": "json", "value": <parsed_json>}` 输出，实现 `parse_draft -> serialize_draft -> parse_draft` **100% 无损等价往返**，且完全不改动 `core::AnimValueType`！
   - **对照 `inline_effect.params[]` Schema 静态类型预检（`draft_validator_params.cpp`）**：
     - 当某 `generator` Clip 或 `effect`/`transition` 绑定的资产是 L3 `inline_effect` 时，校验 `args` 中的参数名与值类型是否匹配 `inline_effect.params[]` 声明（未知参数名报 `UNKNOWN_EFFECT_PARAM` warning，类型不匹配报 `MISMATCHED_EFFECT_PARAM_TYPE` error）。

---

## 3. `RenderPlan` IR（`GeneratorOp`）、`EffectId -> NodeId` 记忆化与 L1 缓存刷新

### 3.1 `Timeline`、`EffectParams` 与 `GeneratorOp` 数据结构

1. **`src/yacut/core/timeline/timeline.hpp`**：
   - `Clip` 新增 `bool is_generator = false;`（与 `is_image`、`is_text` 并列）。
2. **`src/yacut/core/runtime/effect_params.hpp`**：
   - 新增运行时求值结构：
     ```cpp
     struct EvaluatedVectorNodeStyle {
       std::optional<ColorRGBA> fill;
       std::optional<ColorRGBA> stroke;
       std::optional<double> stroke_width;
       std::optional<double> opacity;
       std::optional<bool> visible;

       bool operator==(const EvaluatedVectorNodeStyle&) const noexcept = default;
     };

     struct EvaluatedVectorStyle {
       double trim_start = 0.0;
       double trim_end = 1.0;
       double trim_offset = 0.0;
       EvaluatedVectorNodeStyle global{};
       std::vector<std::pair<std::string, EvaluatedVectorNodeStyle>> overrides;

       bool is_identity() const noexcept {
         return trim_start == 0.0 && trim_end == 1.0 && trim_offset == 0.0 &&
                global == EvaluatedVectorNodeStyle{} && overrides.empty();
       }
       bool operator==(const EvaluatedVectorStyle&) const noexcept = default;
     };
     ```
   - `EvaluatedLayerParams` 与 `AnimatedLayerTransform` 新增 `std::optional<LayerSizingMode> sizing_mode = std::nullopt;`；
   - `EffectParams` 新增按 `(TrackId, ClipId)` 索引的生成器 L1 参数表（存 `AnimatedVectorStyle` + `AnimatedEffectParams generator_args`），提供 `set_generator(...)` 与 `eval_generator(TrackId, ClipId, double local_ms)`，在 `local_ms`（片段局部毫秒）下求值产出 `{ EvaluatedVectorStyle, std::vector<NamedEvaluatedParam> }`！

3. **`src/yacut/core/runtime/render_plan.hpp`**：
   - 新增 0 输入叶子源算子 `GeneratorOp` 并加入 `RenderOp` variant：
     ```cpp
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

     using RenderOp = std::variant<ClipDecodeOp, ImageLoadOp, TextRenderOp, GeneratorOp,
                                   ColorNormalizeOp, EffectOp, TransitionOp, MaskApplyOp,
                                   CompositorOp>;
     ```
   - `SequenceSpec` 新增：
     ```cpp
     struct GeneratorClipSpec {
       LayerSizingMode default_sizing_mode = LayerSizingMode::fit_canvas;
       PortIndex output_count = 1;
     };
     std::unordered_map<ClipId, GeneratorClipSpec> generator_clips;
     ```
     （`compile_draft` 根据绑定的 L3 资产自动填充：`AssetKind::vector` 或外部 `.svg`/`.lot` 或带 `view_box` 的 `inline_effect` 置 `default_sizing_mode = LayerSizingMode::native_size`，无 `view_box` 的 `inline_effect` 置 `fit_canvas`；`output_count` 取 `inline_effect.outputs.size()`，外部 `.yafx` 由 Wave 2 `editor.cpp` 加载包后修正为 `pkg->manifest.outputs.size()`）；
   - `TrackModifierSpec` 扩展多端口跨轨引用字段：
     ```cpp
     std::optional<TrackId> matte_source_track;
     std::optional<EffectId> matte_source_effect;  // Milestone 4：直接引用指定特效实例输出口
     PortIndex matte_source_port = 0;
     std::string matte_source_port_name;           // 供 Wave 2 editor.cpp 对外部 .yafx 解析命名端口
     MaskMode matte_mode = MaskMode::alpha;
     ```
   - **必改项（`render_plan_executor.cpp:115`）**：在 `op_metric_name(const RenderOp& op)` 中补充：
     `if constexpr (std::is_same_v<T, GeneratorOp>) return "render.generator";`（否则 lambda 返回类型推导编译失败！）。

### 3.2 `PlanCompiler` 生成器编译与 Milestone 4 `EffectId -> NodeId` 帧内记忆化（`render_plan.cpp`）

1. **`compile_generator_clip()`**：
   - 当 `clip.is_generator == true` 时：
     - 查 `spec.generator_clips.find(clip.id)` 得 `default_sizing_mode` 与 `output_count`；
     - 查 `effect_params_->eval_layer(clip.track, clip.id, local_ms)`：若 `lp->sizing_mode.has_value()` 则取 `*lp->sizing_mode`，否则取 `default_sizing_mode`；
     - 计算 `raster_scale`：
       - 若有效 `sizing_mode == LayerSizingMode::native_size`：计算当前帧实时缩放幅度 `cur_scale = max(|lp.transform.scale_x|, |lp.transform.scale_y|)`（若无 `effect_params_` 即 `CachedRenderPlanBuilder` 建模板帧，暂填 `canvas_scale`，并在 `apply_effect_params()` L1 刷新时按每帧实时 `cur_scale` 动态更新 `gen_op.raster_scale = canvas_scale * max(cur_scale, 1e-3)` 且同步更新对应 `CompositorLayerDesc::tex_scale` / `MaskApplyOp` 图层 `tex_scale`！这样 L1 关键帧从 `0.5x -> 4.0x` 推镜放大时零 L2 重建、每帧自适应超采样且画布贴纸尺寸严丝合缝！）；
       - 若有效 `sizing_mode == LayerSizingMode::fit_canvas`：`raster_scale = 1.0`；
     - 填充 `GeneratorOp`（含 `progress`、`duration_sec`、`vector_style`、`evaluated_args`），直接产出 `NodeId gen_node = add_node({}, std::move(gen_op), output_count)`（**无需串 `ColorNormalizeOp`**，因为 `GeneratorOp` 底层 Skia GPU / `.yafx` 直接以工作空间 `RGBA16F` 线性 Premultiplied Alpha 或 `BGRA8` 原生出图！），随后正常串联 `apply_clip_effects(...)` 后置滤镜链！

2. **Milestone 4 `compiled_effects_` 帧内记忆化（CRITICAL 单次求值保证）**：
   - 在 `PlanCompiler` 内新增：
     ```cpp
     struct EffectMemoKey {
       const SequenceSpec* spec = nullptr;
       EffectId effect_id = 0;
       std::int64_t pts_ns = 0;
       bool operator==(const EffectMemoKey&) const noexcept = default;
     };
     struct EffectCompiled {
       NodeId node = kInvalidNodeId;
       PortIndex output_count = 1;
       TrackId owner_track = 0;
       ClipId owner_clip = 0;
       std::uint32_t layer = 0;
       Timestamp clip_timeline_start{0};
       LayerSizingMode sizing_mode = LayerSizingMode::fit_canvas;
       double tex_scale = 1.0;
     };
     std::unordered_map<EffectMemoKey, EffectCompiled, EffectMemoHash> compiled_effects_;
     ```
   - 每当 `apply_effect_list()` 或调节层 `append_adj_effect()` 创建 `EffectOp` 节点 `fx_node`（且 `op.instance_id != 0`）时，立即登记 `compiled_effects_[{&spec, op.instance_id, pts.count()}] = EffectCompiled{fx_node, fx->output_count, ...}`；
   - 在 `compile_sequence()` 处理轨道跨轨蒙版时：
     - **分支 1（`modifier->matte_source_effect.has_value()`）**：
       1. 若 `compiled_effects_` 尚未命中该 `EffectId`（说明拥有该特效的轨道排在当前轨道上方、尚未遍历到，或是 `is_guide_track == true` 隐身轨！），在 `spec` 中反查拥有该 `EffectId` 的 `owner_track_id` 并调用 `compile_track(spec, owner_track_id, pts, eff_logical_w, eff_logical_h)`（此调用会写入 `compiled_tracks_` 并顺带把该轨活跃片段的 `EffectOp` 写入 `compiled_effects_`；后续遍历到 `owner_track_id` 时直接 $O(1)$ 命中 `compiled_tracks_` 复用同一节点树！）；
       2. 再次查 `compiled_effects_`：
          - 若命中 `ec`：取 `safe_port = (modifier->matte_source_port < ec.output_count) ? modifier->matte_source_port : 0`，将 `PortRef{ec.node, safe_port}` 作为 `MaskApplyOp` 的第 2 路输入 `inputs[1]`，并用 `ec` 构造 `mask_op.matte_layer`（继承拥有者片段在 `pts` 处的 `transform/crop/opacity/sizing_mode/tex_scale`！）；
          - 若仍未命中（当前时刻 `pts` 该特效所属片段未处于活跃区间）：`MaskApplyOp` 仅传入单输入 `{layer_out}`（触发既有 `matte_eos_or_empty` 透明/反相退化规则！）。
     - **分支 2（`modifier->matte_source_track.has_value()`）**：保持既有 `compile_track` 记忆化，且天然支持当 `matte_source_track` 轨尾节点（如多输出 `GeneratorOp` 或尾置多输出 `EffectOp`）具有 `output_count > 1` 时，按 `PortRef{matte->output.node, safe_port}` 精确拾取 `port 1`！

### 3.3 `CachedRenderPlanBuilder` L1 原地热刷新（`render_plan_cache.cpp`）

- 新增 `CachedGeneratorBinding { NodeId node_id; Clip clip; double canvas_scale; LayerSizingMode default_sizing_mode; };`；
- 在 `CachedRenderPlanBuilder::build()` 缓存命中路径及 `apply_effect_params()` 中：
  - 原地刷新 `GeneratorOp` 的 `local_ts = warp(clip, pts)`、`progress`、`vector_style`、`evaluated_args`、`sizing_mode` 与实时 `raster_scale`；
  - 同步刷新引用了该 `GeneratorOp` 的 `CompositorOp::layers[i]` 与 `MaskApplyOp::{content_layer, matte_layer}` 的 `sizing_mode` 与 `tex_scale`；
- 更新 `find_effect_owner_clip()` 支持向上追溯到 `GeneratorOp` 返回 `gen->clip_id`；
- 更新 `dump_render_plan()` 打印 `Generator(clip=... asset=... progress=... scale=... out=... args=...)`。

---

## 4. 分步执行与验收清单

1. **Step 1（Draft v1 数据模型与 JSON 编解码）**：完成 `draft_model.hpp`、`draft_json_codec.cpp`、`draft_anim_codec.cpp`（含 `inline_effect`、内联/外部 `vector`、`ClipKind::generator`、多端口 `matte`、`vector_style`、结构化 `"json"` 参数无损往返与 `apply_params_patch` L1 增量合并）；
2. **Step 2（强校验器与 JSON Schema）**：更新 `draft_validator_*.cpp` 与 `docs/schema/draft.v1.schema.json`（含 `MISMATCHED_EFFECT_KIND`、`UNKNOWN_MATTE_PORT`、`DANGLING_MATTE_EFFECT`、`from_effect` + `track` 联合 3 色 DFS `MATTE_DEPENDENCY_CYCLE`、L2 误放 L1 字段友好提示）；
3. **Step 3（`RenderPlan` `GeneratorOp`、`compiled_effects_` 记忆化与 L1 缓存）**：更新 `timeline.hpp`、`effect_params.hpp`、`render_plan.{hpp,cpp}`、`render_plan_cache.cpp`、`render_plan_executor.cpp`、`draft_compiler.cpp`，并在 `src/yacut/editor/render_node_evaluator.cpp` 补上 5 行 `GeneratorOp` 编译桩；
4. **Step 4（完备单测 `tests/unit/generator_and_multi_outlet_plan_test.cpp`）**：
   - **往返编解码与 `diff_draft_level` 单测**：验证含 `inline_effect`、内联 `svg`、`type: "generator"`、`from_effect`、`vector_style` 及 `{"type": "json", "value": ...}` 图表数据的草稿 `parse_draft -> serialize_draft -> parse_draft` 100% `operator==` 相等；修改 `vector_style` / `args` / `sizing_mode` 严格判定为 `DraftChangeLevel::l1_params`；
   - **智能 `sizing_mode` 与动态 `raster_scale` 单测**：带 `view_box` 的内联 SVG / `inline_effect` 默认产出 `LayerSizingMode::native_size`，无 `view_box` 的全屏生成器默认产出 `fit_canvas`；L1 `CachedRenderPlanBuilder` 命中时将 `scale_x` 从 `1.0` 热更为 `3.5`，验证 `cache_hits() == 1` 且 `GeneratorOp::raster_scale` 与 `CompositorLayerDesc::tex_scale` 同步更新为 `3.5 * canvas_scale`；
   - **Milestone 4 `EffectId -> NodeId` 单次求值扇出铁证测试**：
     构造双轨草稿：轨 `v1` 挂载 2 出口抠像滤镜 `fx_matte`（`outputs: ["final", "mask"]`），轨 `v2` 声明 `matte: { "from_effect": "fx_matte", "port": "mask", "mode": "alpha" }`（同时测试 `v2` 排在 `v1` 之前与之后两种顺序，以及 `v1` 设为 `guide: true` 隐身轨场景！）：
     1. 断言 `validate_render_plan(plan) == true` 且全图仅有 **唯一 1 个** `EffectOp(fx_matte)` 节点；
     2. 断言主轨下游与 `MaskApplyOp.inputs[1]` 分别指向同一 `NodeId` 的 `:0` 与 `:1` 端口；
     3. 用自定义计数 `IRenderNodeEvaluator` 实跑 `execute_render_plan()`，断言该多出口 `EffectOp` 单帧 `evaluate()` 调用次数严格为 **`1`**，且两路不同端口载荷均零拷贝准确送达！
   - **校验器拦截测试**：覆盖 `from_effect` 自环与跨轨 `A -> fx_on_B` + `B -> track_A` 混合环路（报 `MATTE_DEPENDENCY_CYCLE`）、未知端口名 `"unknown_port"`（报 `UNKNOWN_MATTE_PORT`）、将 `filter` 绑到 `generator` Clip（报 `MISMATCHED_EFFECT_KIND`）；
5. **Step 5**：全量运行 `ctest --output-on-failure` 确保 100% 通过，在独立分支提交清晰 Commit。
