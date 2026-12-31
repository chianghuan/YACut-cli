# YACut 草稿 v1 设计规范（面向 AI Agent 与分层热更新）

> 本文档定义 YACut 草稿 v1（`"version": 1`）的组织形态、触发代价分层、音视频/特效/遮罩/抠像/转场/裁剪/关键帧语义，以及与运行时 `RenderPlan` / `EffectParamsVersion` 的映射关系。

---

## 1. 设计目标与核心原则

YACut 草稿 v1 面向 **AI Agent 生成与增量编辑** 以及 **高性能实时预览/导出引擎** 两大场景，遵循 5 条核心原则：

1. **触发代价物理闭环**：将不同运行时代价的属性物理隔离到独立顶层结构（L3 重资源 / L2 拓扑骨架 / L1 热更参数），引擎可一眼判定最小更新路径。
2. **零算术冗余**：移除 `source.out` 等冗余约束，避免 AI 修改时长或速度时出现自相矛盾的草稿；超出素材真实时长的区域统一返回**透明（视频）/ 静音（音频）**。
3. **扁平、可局部 Patch**：通过稳定的字符串 `id`（经 `DraftIdRegistry` 映射为稳定整数 ID）关联结构与参数；常用几何与裁剪属性扁平化，减少嵌套深度。
4. **全缺省 + 宽容加载**：`params` 中任意节点或字段均可省略（按默认值补齐），孤儿 key 静默忽略；AI 只写拓扑骨架即可运行，调参只需增量 patch `params`。
5. **语义词优先**：常用缓动使用语义名称（`linear` / `hold` / `ease_in` / `ease_out` / `ease_in_out`），自定义贝塞尔控制点仅作为高级可选项。

---

## 2. 三级触发代价模型（L3 / L2 / L1）

```mermaid
flowchart LR
    Draft["草稿变更 / JSON Patch"] --> Check{"按顶层块判定变更层级"}
    Check -->|"canvas / assets 变更"| L3["L3 重资源重建<br/>开关文件 / 重配硬解器 / 重建纹理池<br/>(10~100ms)"]
    Check -->|"tracks 拓扑变更"| L2["L2 Plan 重建<br/>重编译 Timeline & SequenceSpec<br/>失效 RenderPlan 缓存，复用热会话<br/>(0.1~1ms)"]
    Check -->|"仅 params 变更"| L1["L1 参数热更<br/>原子发布 EffectParamsVersion<br/>播放态 60Hz 无感生效<br/>(< 0.05ms)"]
```

| 代价层级 | 对应草稿区块 | 运行时行为 | 典型编辑操作 |
|---|---|---|---|
| **L3（重资源层）** | `canvas`、`assets` | 打开/关闭文件、重建离屏渲染目标或解码会话 | 修改画布分辨率、增删或替换素材路径 |
| **L2（拓扑/Plan 层）** | `tracks`（含 `clips` / `effects` / `audio_effects` / `transitions`） | 重编译 `Timeline` / `SequenceSpec` 并失效 `RenderPlan` 缓存；**按 `(clip_id, path)` 保留热解码会话，按 `(effect_id, kind, model)` 保留热算子会话** | 剪辑起止点、调速/倒放、改 `has_audio`、增删改序特效或转场、切换 AI 模型 |
| **L1（参数热更层）** | `params` | 仅原子发布新快照 `EffectParamsVersion::publish(...)`，下一拍由 `apply_effect_params()` 求值生效；**允许播放中实时拖拽，零管线重建** | 调整位置/缩放/旋转/裁剪/透明度、调滤镜参数、开关 `bypass`、调音量/静音/淡入淡出、编辑关键帧曲线 |

### 增量更新入口
- **高频热更**：宿主/Agent 直接调用 `editor.update_params(params_patch_json)`（仅走 L1，播放中可用）。
- **全量加载自动降级**：即使宿主调用全量 `editor.load(full_draft_json)`，引擎对 `canvas+assets`、`tracks`、`params` 分别做结构比对/哈希，若仅 `params` 变化则自动降级走 L1，若仅 `tracks` 变化则自动走 L2 增量重编译。

---

## 3. 顶层三段式结构总览

```json
{
  "version": 1,
  "canvas": { "width": 1280, "height": 720 },
  "assets": { ... },
  "tracks": [ ... ],
  "params": {
    "tracks": { ... },
    "clips": { ... },
    "effects": { ... }
  }
}
```

---

## 4. L3：画布与素材表（`canvas` / `assets`）

- **`canvas`**：必填对象，作为合成输出分辨率及归一化几何坐标的基准。支持两种写法：
  - 精确像素：`{ "width": 1920, "height": 1080 }`（正整数，若同时出现优先级最高）；
  - 语义化短边快捷写法：`{ "preset": "1080p", "aspect": "9:16" }`（`preset` 支持 `"480p"` / `"720p"` / `"1080p"` / `"1440p"`(`"2k"`) / `"2160p"`(`"4k"`)；`aspect` 默认 `"16:9"`，支持任意 `"W:H"` 如 `"9:16"` / `"1:1"` / `"4:3"` / `"2.39:1"`），解析期展开为精确偶数 `width`/`height`。
- **`assets`**：对象 Map，键为全草稿唯一的资源字符串 `id`（方便 Agent 按 key 增删改查），值为资源描述对象（支持字符串路径简写）。**媒体素材与特效资源包统一在 `assets` 中声明**，共用同一套相对路径解析与资源校验机制：
  ```json
  "assets": {
    "a1": { "path": "media/person.mp4" },
    "a2": "media/bg.mp4",
    "fx_vhs_pkg": { "path": "effects/retro_vhs.yafx" },
    "tr_glitch_pkg": { "path": "transitions/glitch_wipe.yafx" }
  }
  ```
  - 路径均为相对 `resource_root` 的 POSIX 路径；媒体打开失败时不会拒绝整份草稿，引用该素材的 clip 标记为 `offline` 占位保留总时长；特效资源包加载失败时该算子降级为直通并产出 warning。
  - 可选素材级色彩字段（仅对象形态）：
    - **`idt`**：`{ "lut": "luts/dlogm_to_rec709.cube", "output_transfer"?: "bt709"|"srgb"|"linear"|"pq"|"hlg", "output_primaries"?: "bt709"|"display_p3"|"bt2020"|"aces_ap1"|... }`——严格语义化声明素材输入 `.cube` 3D LUT（草稿层不耦合厂商 Preset），加载期自动融合 EOTF 与 Bradford 3×3 色域矩阵烘焙至当前线性工作空间；
    - **`color_override`**：`{ "primaries"?: ..., "transfer"?: ..., "matrix"?: "bt709"|"bt601"|"bt2020_ncl"|"identity", "range"?: "limited"|"full" }`——无 `.cube` 时覆写容器缺失或错误的 `nclx` 色彩元数据。

---

## 5. L2：拓扑骨架（`tracks`）

### 5.1 轨道（`tracks[]`）

```json
{
  "id": "v1",
  "kind": "video",
  "clips": [ ... ],
  "transitions": [ ... ]
}
```

- `id`：全草稿唯一字符串 ID。
- `kind`：`"video"`、`"audio"` 或 `"text"`（`"text"` 语义上属于视频合成轨，便于 Agent/UI 直观分轨管理字幕与标题；**注**：`"text"` 轨道为前瞻规范预留，当前 Draft v1 `draft_model.hpp` 仅解析 `"video"` 与 `"audio"` 轨道）。
- **默认叠放顺序**：`tracks[]` 数组下标即默认图层顺序（从底到顶）；clip 未显式指定 `layer` 时默认继承所属轨道的顺序编号，减少 Agent 维护 `layer` 的心智负担。调节层（`adjustment`）所在轨道位置天然界定其作用范围——仅作用于其下方的全部已合成图层，不影响其上方的文字/水印轨。

### 5.2 片段（`tracks[].clips[]`）

#### 片段类型（`type`）与时间/源起点模型（方案 B + 语义 A）
- `id`：同轨唯一（推荐全草稿唯一）字符串 ID，用于稳定 `ClipId`、热会话复用及 `params.clips[id]` 绑定。
- `type`：
  - `"video"`：视频片段（必填 `asset`、`source.in`；默认 `has_audio: true`）；
  - `"image"`：静态图片/矢量图片段（必填 `asset`，无需 `source`，`has_audio: false`）；
  - `"text"`（**前瞻预留，当前 Draft v1 `draft_model.hpp` 尚未解析**）：文字/标题/字幕片段（`has_audio: false`；可选 `"font": "<asset_id>"` 引用 `assets` 中的外部字体，缺省用系统字体）。支持 3 种时间↔文本来源：
    1. **单句标题**：无 `asset` / `source`，直接在 `params.clips[id].text` 写静态文本（铺满整个 clip）；
    2. **内联字幕/逐词时间轴**：无 `asset` / `source`，在 `params.clips[id].cues[]` 中写句级 `[start, end)` 与可选词级 `words[]`（局部 ms，支持 L1 实时改字与微调时间点，所有句子共享同一套样式与动效）；
    3. **外挂字幕文件**：通过 `asset` 引用 `assets` 中的 `.srt` / `.vtt` / `.ass` 文件，并配合 `source.in` / `speed` 同步对齐（适合长视频大批量字幕）。
  - `"adjustment"`（**前瞻预留，当前 Draft v1 `draft_model.hpp` 尚未解析**）：调节层片段（无需 `asset` 与 `source`，`has_audio: false`；对其下方全部图层的合流结果依次施加自身 `effects[]`，并受 `params.clips[id]` 的 `opacity` / `crop_*` 控制作用强度与区域，不影响其上方轨道）；
  - `"audio"`：纯音频片段（仅用于 `audio` 轨，必填 `asset`、`source.in`）。
  - > **当前解析边界**：当前 Draft v1（`src/yacut/draft/draft_model.hpp`）实际解析 `video` / `image` / `audio` 三类片段；`text` 与 `adjustment` 为后续阶段预留。
- `asset`：引用 `assets` 中的键（`video` / `image` / `audio` 必填；`text` / `adjustment` 不需要）。
- `timeline`：必填 `{ "start": <ms>, "end": <ms> }`（下闭开区间 `[start, end)`，整数毫秒，`start >= 0`，`end > start`）。
- `source`：音视频必填 `{ "in": <ms> }`（非负整数；`image` 无需）；**不提供 `source.out`**（若旧草稿残留 `source.out` 则静默忽略）。
  - **正放（`reversed: false`）**：源时刻从 `source.in` 向前推进：`t_src = in + (t - start) * speed`。
  - **倒放（`reversed: true`）**：源时刻从 `source.in` 向后推进：`t_src = in - (t - start) * speed`。
  - **音频变速不变调（`preserve_pitch`）**：可选 `bool`（L2 拓扑字段，默认 `true`）；当 `speed != 1.0` 且 `preserve_pitch: true` 时，音频管线启用多声道流式 Signalsmith Stretch 保音高变速（`0.1x–8.0x`，`> 8.0x` 自动静音，实时 `presetCheaper` / 导出 `presetDefault`）；设为 `false` 时回退传统线性插值变调变速。
  - **曲线变速扩展位**：未来支持 `speed_curve`（横轴归一化 `u ∈ [0, 1]` 的速度曲线），源时刻由积分 $t_{\text{src}}(\tau) = \text{source.in} \pm \int_0^\tau v(u)\,du$ 计算，时间线时长仍由 `timeline.end - timeline.start` 唯一确定。
  - **越界行为**：常规片段默认采用 `transparent`（当 `t_src < 0` 或 `t_src >= asset_duration` 时，视频该层输出透明，音频输出静音 `0.0`）；在 `track.transitions[]` 的 `handle` 展开模式下，允许通过 `overflow` 字段指定 `"freeze_edge"`（默认，定格首/尾帧以支持任意长转场）、`"transparent"` 或 `"loop"`（按源时长取模循环），透传至 `Clip::overflow_policy` → `ClipDecodeOp::overflow_policy` 确定性执行。

#### 音视频绑定约定（`has_audio`）
- 底层 `VideoPipeline` 与 `AudioPipeline` 物理隔离，但在草稿层 `video` 片段默认携带伴随音频：
  - `has_audio`（bool，**L2 拓扑字段**）：`video` 片段默认 `true`，`image` 强制 `false`。
  - `has_audio: false`（如已音画分离、或明确无需声音的画中画）：编译期不进入 `audio_timeline()`，零音频资源开销。
  - **音画分离操作**：将原视频 clip 设为 `has_audio: false`，同时在 `audio` 轨新建独立 clip 引用同一个 `asset`。
  - 只要 `has_audio: true`，其 `volume / mute / fade_in / fade_out` 全部作为 **L1 参数**放在 `params.clips[clip_id]`，运行期静音仅跳过混音采样而不拆建音频管线，保证播放中拖动音量到 0 再拖回零卡顿、不破音。

### 5.3 视觉算子链：统一 Effect / Mask / 抠像（`clip.effects[]`）

> **当前解析边界**：当前 Draft v1（`draft_model.hpp` 中的 `DraftClipEffect{id, asset_id}`）仅解析 `id` 与 `asset` 字段（用于绑定 `.yafx` 资源包）；下文中的 `kind`、`entry`、`mask_from`、`matte_from` 均为前瞻规范预留，尚未接入当前解析器。

草稿拓扑**不单独拆分 `masks[]`**，所有视觉算子统一表达为有序链 `effects[]`，并且**不按特效类型做 case-by-case Schema 定制**，而是统一抽象为两种来源：

1. **命名特效（Built-in / Named Effect）**：通过 `"kind": "<name>"` 指定引擎内置算子（如 `"gaussian_blur"`、`"ai_matting"`、`"chroma_key"`、`"mask_rect"`、`"track_matte"`）。
2. **资源包特效（Resource-Package Effect）**：通过 `"asset": "<asset_id>"` 引用顶层 `assets` 中的特效资源包（如 EffectSDK `.yafx` / `.bundle` / `.cube` LUT / Shader 包），可选 `"entry"` 指定包内子算子入口名；资源包自身声明其接受的参数列表，草稿侧在 `params.effects[id].args` 中传入任意个参数，**新增任意资源包特效无需修改草稿 Schema 或解析器**。

按 DAG 端口形态，视觉算子分为 3 类（命名特效与资源包特效均适用）：

| 类别 | 端口形态 | 典型示例 | 说明 |
|---|---|---|---|
| **自产自销型** | `1-in 1-out` (`RGBA -> RGBA`) | `gaussian_blur`、`chroma_key`、`ai_matting`、`mask_rect`、资源包滤镜/风格化特效 | 占 90% 场景。色度抠像、AI 抠像和几何 Mask 直接在算子内算出 alpha 并乘回当前帧（Premultiplied Alpha）。 |
| **多输出复用型** | `1-in 2-out` (`RGBA -> (RGBA, Mask)`) | `ai_matting`、`chroma_key` 或声明产出 mask 端口的资源包 | 上游抠像算子同时输出 `mask` 端口；下游节点在拓扑上声明 `"mask_from": "<effect_id>"`，借由 `RenderPlan` 的 `NodeEvalSlot` 扇出只执行一次推理（如“人物清晰、背景模糊”）。 |
| **外部遮罩型** | `2-in 1-out` (`(Base, Matte) -> RGBA`) | `track_matte` | 通过 `"matte_from": "<clip_id>"` 引用外部素材/轨道作为 alpha/luma 遮罩。 |

- **每个 Effect 节点必须有唯一 `id`**（经 `DraftIdRegistry::intern_effect` 映射为稳定 `EffectId`）：
  1. 绑定 `params.effects[id]` 中的 L1 热更参数；
  2. 作为有状态算子（如 AI 抠像时序隐状态、资源包渲染实例、3D LUT 纹理）的会话保活键；
  3. 作为 `mask_from` 等 DAG 内部引用的目标键。
- **L2/L3 与 L1 切分**：决定算子实例与重资源的字段（`kind`、`asset`、`entry`、`mask_from`、`matte_from`）写在拓扑节点内；所有可变参数与 `bypass` 开关统一写在 `params.effects[id]`。

### 5.4 音频算子链（`clip.audio_effects[]`）

> **当前解析边界**：`clip.audio_effects[]` 为前瞻规范预留，当前 Draft v1（`draft_model.hpp`）尚未解析该字段。

- 在视频 clip（当 `has_audio: true`）或音频 clip 上使用独立字段 `audio_effects[]`，同样统一支持**命名特效（`kind`）**与**资源包特效（`asset`）**（如 `{ "id": "afx_dn", "kind": "voice_denoise" }` 或 `{ "id": "afx_hall", "asset": "fx_reverb_pkg" }`）；
- 与视频 `effects[]` 分域避免执行顺序歧义，但所有热更参数统一收归顶层 `params.effects[id]`，保持 L1 热更入口唯一。

### 5.5 转场（`track.transitions[]`）

- 草稿层采用**声明式转场 SSOT**（详见 [effect_package_design.md](effect_package_design.md) §3.1）：`clips[]` 保存干净的逻辑拼接坐标，`track.transitions[]` 作为转场时长、对齐方式与展开策略的唯一真值，由 `compile_draft()` 确定性展开为运行时物理交叠 `Timeline` 与 `TrackModifierSpec::transitions`。
- 在视频轨道级声明：
  ```json
  "transitions": [
    {
      "id": "tr1",
      "from_clip": "c1",
      "to_clip": "c2",
      "asset": "pkg_burn_wipe",
      "duration": 1200,
      "alignment": 0.5,
      "layout": "handle",
      "overflow": "freeze_edge"
    },
    {
      "id": "tr2",
      "from_clip": "c2",
      "to_clip": "c3",
      "asset": "com.yacut.transition.burn_wipe",
      "duration": 800,
      "layout": "ripple"
    }
  ]
  ```
  - `from_clip` / `to_clip`：同视频轨逻辑相邻片段的 `id`（`from.timeline.end == to.timeline.start`）；
  - `asset`：引用 L3 `assets{}` 中的外部 `.yafx` 资源包键（如 `cross_dissolve.yafx` 或按需动态生成的 `.yafx`），或引用经 `YACutEditor::register_effect_package()` 注册的逻辑 `package_id`；省略或包不可用时直接执行硬切（`hard_cut`）兜底；
  - `duration`：合成后的总交叠时长（毫秒，`> 0`）；
  - `alignment` $\in [0.0, 1.0]$（默认 `0.5`，仅 `handle` 模式生效）：剪辑点落在转场区间内的比例（$\text{pre} = \text{round}(\text{duration} \times \text{alignment})$，$\text{post} = \text{duration} - \text{pre}$）；
  - `layout`：`"handle"`（默认，借用余量向剪辑点前后展开，不改变总时长）或 `"ripple"`（后继片段整体左移 `duration`，缩短总时长）；
  - `overflow`：`"freeze_edge"`（默认）/ `"transparent"` / `"loop"`。
- **向下兼容与缺省兜底**：同轨两片段未写 `transitions[]` 但已物理交叠、或转场未绑定有效外部 `.yafx` 包时，视频侧直接执行硬切（`"hard_cut"`，`progress < 0.5 ? A : B`）兜底；伴随音频自动按展开窗口同步并施加不低于 `duration` 的交叉淡化底线。
- **单 Pass 与 Multi-Pass `.yafx` 统一支持**：同一声明格式无缝覆盖无脚本单 Pass（如 `burn_wipe.yafx` / Draft 17）、Lua 5.4 脚本单 Pass（如 `burn_wipe_lua.yafx` / Draft 18）以及 Phase 5 多 Pass 声明式编排资源包（如 `glow_burn_wipe.yafx` / Draft 19，支持 `shaders{}` 多着色器、`"rt_*"` 临时 RT 乒乓与 `builtin:*` 条件短路）；转场参数（如 `intensity`、`edge_color`、`glow`、`blur_passes` 等）统一放在 `params.effects[tr_id]`（`bypass` + `args`，时间域为归一化进度 `t ∈ [0.0, 1.0]`），支持播放态 L1 零 rebuild 热更。

---

## 6. L1：全量热更参数表（`params`）

`params` 下分 `tracks`、`clips`、`effects` 三个命名空间，键均为对应节点的字符串 `id`。**所有节点和字段均可选**，未出现即使用默认值；引用不存在 `id` 的孤儿条目静默忽略。

### 6.1 轨道参数（`params.tracks[track_id]`）

| 字段 | 类型 | 默认值 | 说明 |
|---|---|---|---|
| `volume` | `AnimFloat` | `1.0` | 整轨音频增益（叠乘到轨内 clip） |
| `mute` | `bool` | `false` | 整轨静音开关 |

### 6.2 片段参数（`params.clips[clip_id]`）

采用**扁平标量字段**，所有浮点属性均支持静态值或关键帧动画（`AnimFloat`）：

| 分组 | 字段 | 类型 | 默认值 | 说明 |
|---|---|---|---|---|
| **变换** | `x`、`y` | `AnimFloat` | `0.0` | 归一化画布平移（`1.0` = 1 倍画布宽/高） |
| | `scale` | `AnimFloat` | `1.0` | 等比缩放语法糖（等价于 `scale_x = scale_y = scale`） |
| | `scale_x`、`scale_y` | `AnimFloat` | 继承 `scale` | 非等比缩放；显式指定时覆盖对应轴的 `scale` |
| | `rotation` | `AnimFloat` | `0.0` | 顺时针旋转角度（度） |
| | `anchor_x`、`anchor_y` | `AnimFloat` | `0.5` | 变换锚点（归一化源画面坐标，`0.5` 为中心） |
| | `flip_x`、`flip_y` | `bool` | `false` | 围绕锚点的水平/垂直原位镜像翻转（与正向 `scale`/`rotation` 完全正交，L1 热更） |
| **裁剪** | `crop_left`、`crop_top`、`crop_right`、`crop_bottom` | `AnimFloat` | `0.0` | 源画面四边向内裁切比例（范围 `[0.0, 1.0)`，分辨率无关） |
| **混合** | `opacity` | `AnimFloat` | `1.0` | 图层不透明度（`[0.0, 1.0]`）；对调节层表示整体调色强度混合比 |
| | `blend_mode` | `string` | `"normal"` | 图层混合模式（L1 热更，省略或 `null` 视为 `"normal"`/`"source_over"`）：支持 `"normal"`/`"source_over"`、`"add"`、`"multiply"`、`"screen"`、`"overlay"`、`"soft_light"`（线性工作空间下 `overlay`/`soft_light` 采用感知对齐 Linear→sRGB→Blend→Linear） |
| **文字**（仅 `type: "text"`，*前瞻预留，当前 Draft v1 尚未解析*） | `text` | `string` | `""` | 单句标题文本（支持 `\n` 换行，等价于铺满整段 clip 的单条 cue） |
| | `cues` | `Cue[]` | `[]` | 时间↔文本映射数组（局部 ms）：每项 `{ "start", "end", "text", "words"?: [{ "start", "end", "text" }] }`；覆盖句级字幕与逐词卡拉 OK 高亮，L1 实时热更；无匹配 cue 的空隙自动透明 |
| | `font_size` | `AnimFloat` | `0.06` | 字号（相对画布高度的归一化比例，或由渲染器按画布换算） |
| | `color` | `float[4]` | `[1,1,1,1]` | 文字 RGBA 颜色 |
| | `highlight_color` | `float[4]` | 继承 `color` | 逐词 `words[]` 命中当前时刻时的高亮 RGBA 颜色（卡拉 OK / 提词） |
| | `stroke_color`、`stroke_width` | `float[4]` / `AnimFloat` | `[0,0,0,1]` / `0.0` | 描边颜色与宽度 |
| | `bg_color` | `float[4]` | `[0,0,0,0]` | 字幕底框 RGBA（默认全透明） |
| | `align` | `string` | `"center"` | 对齐方式：`"left"` / `"center"` / `"right"` |
| | `line_spacing` | `AnimFloat` | `1.2` | 行距倍率 |
| **音频** | `volume` | `AnimFloat` | `1.0` | 片段音频增益（`>= 0.0`） |
| | `mute` | `bool` | `false` | 片段静音开关 |
| | `fade_in`、`fade_out` | `int` (ms) | `0` | 片段首尾音频淡入/淡出时长 |

#### `crop` 详细语义
1. **分辨率无关**：使用 `[0.0, 1.0)` 归一化边内缩（Inset），切换代理/原片时裁切比例不变，Agent 无需预探测视频像素尺寸即可编写裁切。
2. **不自动重拉伸**：裁切仅限定源纹理的可见 UV 区域 `[crop_left, 1 - crop_right] × [crop_top, 1 - crop_bottom]`，不改变源画面基准缩放与主体位置（拖拽裁切边时画面不抖动）。
3. **执行顺序**：`解码/归一化 → clip.effects[] → crop + transform + opacity 合成`。
4. **越界容错**：若 `crop_left + crop_right >= 1.0` 或 `crop_top + crop_bottom >= 1.0`，该层视为全裁空（输出透明/跳过绘制），不报错。

### 6.3 特效与转场参数（`params.effects[effect_id]`）

所有命名特效、资源包特效、音频特效与转场**共用完全统一的参数包格式**，不做 case-by-case 结构分化：

```json
"fx_vhs": {
  "bypass": false,
  "args": {
    "intensity": {
      "keyframes": [
        { "t": 0,    "v": 0.2, "easing": "ease_in_out" },
        { "t": 2000, "v": 0.85 }
      ]
    },
    "scanline_density": 0.65,
    "tint": [1.0, 0.92, 0.85, 1.0],
    "mode": "ntsc",
    "enable_grain": true
  }
}
```

- `bypass`（`bool`，默认 `false`）：置 `true` 时执行期直通跳过（转场按 `progress < 0.5 ? A : B` 硬切），零自定义 Shader 开销，不重建 DAG，也不销毁资源包/模型会话。
- `args`（任意键值字典 `map<string, core::AnimValue>`）：支持全部 9 种 `core::AnimValueType`，既支持显式 `"type"` 标签对象（`{ "type": "f64"|"i64"|"bignumber"|"bool"|"vec2"|"vec3"|"vec4"|"rgba"|"string", "value": ... }` 或 `{ "type": "...", "keyframes": [...] }`，完整保真 `rgba` 色彩空间与 `i64`/`bignumber` 精度），也支持裸字面量自动推断（`number`→`f64`、`bool`、`string`、2/3/4 元数字数组→`vec2`/`vec3`/`vec4` 以及省略 `"type"` 的关键帧数组），所有类型均支持静态值与关键帧曲线（规范键名 `"easing"`，同时兼容别名 `"interp"`；及 `ease`/`in_handle`/`out_handle`/`mode`/`in_spatial`/`out_spatial`）无损序列化往返。
- 算子运行期按自身声明的参数表从 `args` 取值，未提供的参数使用算子/资源包自带默认值，多余未知键静默忽略。

### 6.4 属性关键帧统一表达（`AnimFloat`）

任何 `AnimFloat` 字段支持两种同构写法：

1. **静态标量**：`"opacity": 0.8`
2. **关键帧对象**：
   ```json
   "opacity": {
     "keyframes": [
       { "t": 0,    "v": 0.0, "easing": "ease_out" },
       { "t": 500,  "v": 1.0, "easing": "hold" },
       { "t": 2500, "v": 1.0, "easing": "bezier", "ease": [0.42, 0.0, 0.58, 1.0] },
       { "t": 3000, "v": 0.0 }
     ]
   }
   ```

- **时间基准 `t`**：
  - Clip 及其内部 Effect 的属性：`t` 为相对 `clip.timeline.start` 的局部毫秒数（平移 clip 时关键帧自动跟随）；
  - Track 级属性：`t` 为全局时间线毫秒数；
  - Transition 属性：`t` 为转场归一化进度 `[0.0, 1.0]`。
- **插值模式 `easing`**（规范字段名，解析器同时兼容 `"interp"` 作为别名；定义当前关键帧到下一关键帧之间的过渡，默认 `"linear"`）：
  - `"linear"`：线性插值；
  - `"hold"`：阶跃打点（保持当前值直至下一关键帧瞬变）；
  - `"ease_in"` / `"ease_out"` / `"ease_in_out"`：内置标准三次缓动预设（Agent 优先使用）；
  - `"bezier"` + `"ease": [x1, y1, x2, y2]`：自定义归一化 `[0, 1]` 三次贝塞尔缓动（单调无折返）。
- **首尾关键帧之外**：`t <= first.t` 恒取 `first.v`，`t >= last.t` 恒取 `last.v`（clamp 到首尾值）。

---

## 7. 完整草稿示例

下面是一份可直接解析的标准 JSON 完整示例，涵盖 **媒体素材 + 字体 + 特效/转场/调色资源包、背景视频正/倒放与资源包转场、前景抠像 `mask_from` 复用与 Crop、调节层全局调色、文字轨关键帧动画、贴纸静态图与音频混音**：

```json
{
  "version": 1,
  "canvas": {
    "width": 1280,
    "height": 720
  },
  "assets": {
    "person": { "path": "media/person.mp4" },
    "scenery": { "path": "media/scenery.mp4" },
    "badge": { "path": "media/badge.png" },
    "bgm": { "path": "media/bgm.m4a" },
    "font_sans": { "path": "fonts/NotoSansSC-Bold.ttf" },
    "pkg_vhs": { "path": "effects/retro_vhs.yafx" },
    "pkg_cinema_lut": { "path": "luts/teal_orange.cube" },
    "pkg_glitch_tr": { "path": "transitions/glitch_wipe.yafx" },
    "pkg_title_anim": { "path": "effects/title_pop_in.yafx" },
    "pkg_reverb": { "path": "audio_fx/concert_hall.yafx" }
  },
  "tracks": [
    {
      "id": "v_bg",
      "kind": "video",
      "clips": [
        {
          "id": "bg1",
          "type": "video",
          "asset": "scenery",
          "has_audio": false,
          "timeline": { "start": 0, "end": 3000 },
          "source": { "in": 0 },
          "speed": 1.0,
          "reversed": false,
          "effects": [
            { "id": "fx_bg_vhs", "asset": "pkg_vhs", "entry": "vhs_main" }
          ]
        },
        {
          "id": "bg2",
          "type": "video",
          "asset": "scenery",
          "has_audio": false,
          "timeline": { "start": 3000, "end": 5500 },
          "source": { "in": 5000 },
          "speed": 1.25,
          "reversed": true
        }
      ],
      "transitions": [
        {
          "id": "tr_bg",
          "from_clip": "bg1",
          "to_clip": "bg2",
          "asset": "pkg_glitch_tr",
          "duration": 1000,
          "alignment": 0.5,
          "layout": "handle",
          "overflow": "freeze_edge"
        }
      ]
    },
    {
      "id": "v_fg",
      "kind": "video",
      "clips": [
        {
          "id": "fg1",
          "type": "video",
          "asset": "person",
          "has_audio": true,
          "timeline": { "start": 0, "end": 5000 },
          "source": { "in": 1000 },
          "speed": 1.0,
          "reversed": false,
          "effects": [
            { "id": "fx_mat", "kind": "ai_matting" },
            { "id": "fx_blur", "kind": "gaussian_blur", "mask_from": "fx_mat" },
            { "id": "fx_mask", "kind": "mask_rect" }
          ],
          "audio_effects": [
            { "id": "afx_dn", "kind": "voice_denoise" },
            { "id": "afx_reverb", "asset": "pkg_reverb" }
          ]
        }
      ]
    },
    {
      "id": "v_adj",
      "kind": "video",
      "clips": [
        {
          "id": "adj1",
          "type": "adjustment",
          "timeline": { "start": 0, "end": 5000 },
          "effects": [
            { "id": "fx_adj_lut", "asset": "pkg_cinema_lut" },
            { "id": "fx_adj_vignette", "kind": "vignette" }
          ]
        }
      ]
    },
    {
      "id": "t_title",
      "kind": "text",
      "clips": [
        {
          "id": "title1",
          "type": "text",
          "font": "font_sans",
          "timeline": { "start": 200, "end": 4200 },
          "effects": [
            { "id": "fx_title_anim", "asset": "pkg_title_anim" }
          ]
        }
      ]
    },
    {
      "id": "t_subtitle",
      "kind": "text",
      "clips": [
        {
          "id": "sub1",
          "type": "text",
          "font": "font_sans",
          "timeline": { "start": 0, "end": 5000 }
        }
      ]
    },
    {
      "id": "v_overlay",
      "kind": "video",
      "clips": [
        {
          "id": "logo1",
          "type": "image",
          "asset": "badge",
          "timeline": { "start": 500, "end": 4500 }
        }
      ]
    },
    {
      "id": "a_bgm",
      "kind": "audio",
      "clips": [
        {
          "id": "bgm1",
          "type": "audio",
          "asset": "bgm",
          "timeline": { "start": 0, "end": 5000 },
          "source": { "in": 0 }
        }
      ]
    }
  ],
  "params": {
    "tracks": {
      "a_bgm": { "volume": 0.35, "mute": false }
    },
    "clips": {
      "fg1": {
        "x": 0.0,
        "y": 0.0,
        "scale": 0.85,
        "rotation": 0.0,
        "crop_top": 0.05,
        "crop_bottom": 0.05,
        "opacity": {
          "keyframes": [
            { "t": 0, "v": 0.0, "interp": "ease_out" },
            { "t": 400, "v": 1.0, "interp": "hold" },
            { "t": 4600, "v": 1.0, "interp": "ease_in" },
            { "t": 5000, "v": 0.0 }
          ]
        },
        "volume": 1.0,
        "mute": false,
        "fade_in": 100,
        "fade_out": 200
      },
      "adj1": {
        "opacity": {
          "keyframes": [
            { "t": 0, "v": 0.0, "interp": "linear" },
            { "t": 800, "v": 0.85 }
          ]
        },
        "crop_left": 0.0
      },
      "title1": {
        "text": "YACut 2.0\nAI-Native NLE",
        "font_size": 0.075,
        "color": [1.0, 1.0, 1.0, 1.0],
        "stroke_color": [0.0, 0.0, 0.0, 0.85],
        "stroke_width": 0.004,
        "align": "center",
        "x": 0.0,
        "y": -0.32,
        "opacity": {
          "keyframes": [
            { "t": 0, "v": 0.0, "interp": "ease_out" },
            { "t": 250, "v": 1.0, "interp": "hold" },
            { "t": 3700, "v": 1.0, "interp": "ease_in" },
            { "t": 4000, "v": 0.0 }
          ]
        }
      },
      "sub1": {
        "cues": [
          {
            "start": 200,
            "end": 2200,
            "text": "欢迎来到 YACut",
            "words": [
              { "start": 200, "end": 800, "text": "欢迎" },
              { "start": 800, "end": 1400, "text": "来到" },
              { "start": 1400, "end": 2200, "text": "YACut" }
            ]
          },
          {
            "start": 2400,
            "end": 4600,
            "text": "面向 AI 的视频剪辑引擎"
          }
        ],
        "font_size": 0.05,
        "color": [1.0, 1.0, 1.0, 1.0],
        "highlight_color": [1.0, 0.85, 0.2, 1.0],
        "bg_color": [0.0, 0.0, 0.0, 0.45],
        "align": "center",
        "x": 0.0,
        "y": 0.38
      },
      "logo1": {
        "x": {
          "keyframes": [
            { "t": 0, "v": 0.95, "interp": "ease_out" },
            { "t": 300, "v": 0.80 }
          ]
        },
        "y": 0.08,
        "scale": 0.25,
        "opacity": 0.9
      },
      "bgm1": {
        "volume": 1.0,
        "fade_in": 300,
        "fade_out": 500
      }
    },
    "effects": {
      "fx_bg_vhs": {
        "bypass": false,
        "args": {
          "intensity": {
            "keyframes": [
              { "t": 0, "v": 0.2, "interp": "ease_in_out" },
              { "t": 2500, "v": 0.8 }
            ]
          },
          "scanline_density": 0.65,
          "chromatic_shift": 0.012,
          "tint": [1.0, 0.94, 0.88, 1.0],
          "mode": "ntsc",
          "enable_grain": true
        }
      },
      "tr_bg": {
        "bypass": false,
        "args": { "angle": 45.0, "glitch_blocks": 12.0, "feather": 0.08 }
      },
      "fx_mat": {
        "bypass": false,
        "args": { "feather": 2.0, "invert": false }
      },
      "fx_blur": {
        "bypass": false,
        "args": { "radius": 10.0, "invert_mask": true }
      },
      "fx_mask": {
        "bypass": false,
        "args": { "rect": [0.05, 0.0, 0.95, 1.0], "feather": 0.02, "invert": false }
      },
      "fx_adj_lut": {
        "bypass": false,
        "args": { "intensity": 0.8 }
      },
      "fx_adj_vignette": {
        "bypass": false,
        "args": { "strength": 0.35, "radius": 0.75 }
      },
      "fx_title_anim": {
        "bypass": false,
        "args": { "in_ms": 250, "bounce": 0.3 }
      },
      "afx_dn": {
        "bypass": false,
        "args": { "strength": 0.7 }
      },
      "afx_reverb": {
        "bypass": false,
        "args": { "wet": 0.25, "decay_s": 1.4, "room": "medium_hall" }
      }
    }
  }
}
```

---

## 8. 与运行时架构的对接与迁移路线

1. **ID 稳定映射（`DraftIdRegistry`）**：扩展 `intern_effect(scoped_key) -> EffectId`，与现有 `AssetId / TrackId / ClipId` 统一管理；`params` 中所有字符串键在加载/patch 阶段一次性解析为整数 ID，渲染热路径零字符串查找。
2. **参数版本化（`EffectParamsVersion` · 已落地）**：
   - `EffectParams` 已基于泛型 `core::AnimTrack<T>` 与 `AnimatedEffectParams`（支持全部 9 种 `AnimValueType`、`bypass` 与关键帧曲线）全面落地，统一承载 `ClipParams`（变换、旋转、锚点、裁剪、不透明度、音频增益/静音/淡入淡出）与 `EffectNodeParams`（`params.effects[id]`）；
   - `AudioPipeline` 已同步从 `EffectParamsVersion` 读取 `volume / mute / fade`（含 64-sample Sub-block 音量关键帧与 ~5ms Gain Ramping），实现音视频与特效/转场参数的纯 L1 播放态热更。
3. **增量加载自动降级**：在 `YACutEditor::load()` 内部按 `canvas+assets`、`tracks`、`params` 分块比对，自动选择 L1 / L2 / L3 最小代价路径；同时暴露 `YACutEditor::update_params(std::string_view params_json)` 供 Agent/UI 高频热更。
4. **格式策略与实现进展**：项目处于预发布开发期，**已直接统一采用本规范的三段式 JSON 格式，不保留旧版 `version == 1` 内联数组/attachments 兼容分支**；关键帧已升级为泛型 `core::AnimTrack<T>` + 显式 `AnimValueType` / `ParamSchema`（含比例缓动、Value Graph 相对手柄与 `Vec2/3` 空间路径），详细逐项实现进展见 [draft_implementation_plan.md](draft_implementation_plan.md)。
