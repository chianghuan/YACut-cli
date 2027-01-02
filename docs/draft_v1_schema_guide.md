# YACut Draft v1 Schema 指南（面向开发者与 AI Agent）

> 配套正式 JSON Schema（Draft 2020-12）：[draft.v1.schema.json](schema/draft.v1.schema.json)
> C++ 校验器入口：`yacut::draft::validate_draft_json()`（`src/yacut/draft/draft_validator.hpp`）

本文档为 YACut Draft v1 提供完整的字段契约、三层热更新边界规则、典型功能示例以及 AI Agent 常见校验错误修复手册，所有定义均与 `src/yacut/draft/draft_json_codec.cpp`、`src/yacut/draft/draft_anim_codec.cpp`、`src/yacut/draft/draft_compiler.cpp` 严格对齐。

---

## 1. 快速上手：最小可运行草稿

以下是一份可通过 `validate_draft_json()` 与 `parse_draft()` 零错误校验的最小草稿：

```json
{
  "version": 1,
  "canvas": { "width": 1280, "height": 720 },
  "assets": {
    "a1": "media/demo.mp4"
  },
  "tracks": [
    {
      "id": "v1",
      "kind": "video",
      "clips": [
        {
          "id": "c1",
          "type": "video",
          "asset": "a1",
          "timeline": { "start": 0, "end": 5000 },
          "source": { "in": 0 }
        }
      ]
    }
  ]
}
```

核心约定：
- 所有时间字段（`timeline.start` / `timeline.end` / `source.in` / `duration` / `fade_in` / `fade_out`）单位均为 **整数毫秒（ms）**。
- `timeline` 为左闭右开区间 `[start, end)`，必须满足 `start >= 0` 且 `end > start`。
- 对 `graphic` / `image` / `adjustment` / `text` 片段，`timeline.end` 支持写入 `"auto"`：引擎会在每次编译/更新草稿时自动取所有固定时长片段的最大 `end`（若无任何固定时长片段则默认 `10000 ms`），`video` / `audio` 片段不支持 `"auto"`。
- 省略 `source.out`（方案 B：源结束点由 `(end - start) * speed` 自动推导，消除算术冗余）。
- 所有 `params` 字段均可选，省略与显式写入默认值在内存模型下严格等价。

---

## 2. L3 / L2 / L1 三层热更新边界规则

YACut 草稿按运行时代价物理切分为三层，供引擎自动判级（`diff_draft_level()`）与增量热更：

| 层级 | 对应 JSON 区块 | 运行时代价 | 典型修改场景 | 播放态热更能力 |
|---|---|---|---|---|
| **L3 重资源层** | `canvas`、`assets` | 10 ~ 100 ms（重开文件 / 重建纹理池 / 烘焙 IDT LUT） | 改分辨率、增删/替换素材路径、改 `idt` / `color_override` | 需重载会话 |
| **L2 拓扑骨架层** | `tracks[]`（含 `clips[]`、`effects[]`、`transitions[]`） | 0.1 ~ 1 ms（重编译 `Timeline` 并失效 `RenderPlan` 缓存，复用热解码会话） | 剪辑起止点、改 `speed` / `reversed` / `preserve_pitch` / `has_audio`、增删特效/转场 | 增量重编译，热会话保活 |
| **L1 热更参数层** | `params`（`tracks` / `clips` / `effects`） | < 0.05 ms（原子发布 `EffectParamsVersion`） | 拖拽 `x`/`y`/`scale`/`rotation`/`opacity`/`crop_*`、改 `blend_mode`、调音量/淡入淡出、开关 `bypass`、调关键帧 | **60Hz 播放态无感实时生效** |

> **AI Agent 最佳实践**：
> - 初次生成时间线时输出完整草稿（含 `canvas` / `assets` / `tracks` / `params`）。
> - 后续只调整位置、缩放、混合模式、音量、特效参数时，仅修改 `params`（或走 RFC 7396 Merge Patch `apply_params_patch()`），将字段置为 `null` 可重置为默认值。

---

## 3. 完整字段参考表

### 3.1 顶层结构

| 字段 | 类型 | 必填 | 默认值 | 层级 | 说明 |
|---|---|---|---|---|---|
| `version` | `integer` | 否 | `1` | 元信息 | 草稿格式版本，必须 `>= 1`（当前实现目标为 `1`，`> 1` 触发 warning） |
| `canvas` | `object` | **是** | — | L3 | 输出画布尺寸（像素宽高或语义化 `preset` + `aspect`） |
| `assets` | `object` | 否（推荐必填） | `{}` | L3 | 素材与 `.yafx` 资源包字典，键为非空唯一 `asset_id` |
| `tracks` | `array<Track>` | **是** | — | L2 | 轨道列表，数组下标即默认底→顶叠放顺序 |
| `params` | `object` | 否 | `{}` | L1 | 热更参数表，包含 `tracks` / `clips` / `effects` 三个命名空间 |

### 3.2 画布（`canvas`）

支持两种互斥写法（若同时出现 `width` + `height` 与 `preset`，显式像素优先）：

| 字段 | 类型 | 必填 | 默认值 | 取值范围 / 枚举 | 说明 |
|---|---|---|---|---|---|
| `width` | `integer` | 写法一必填 | — | `[1, 4294967295]` | 画布宽度（像素） |
| `height` | `integer` | 写法一必填 | — | `[1, 4294967295]` | 画布高度（像素） |
| `preset` | `string` | 写法二必填 | — | `"480p"`, `"720p"`, `"1080p"`, `"1440p"`(`"2k"`), `"2160p"`(`"4k"`)（大小写不敏感） | 语义化短边分辨率预设，解析期自动按 `aspect` 展开为精确偶数宽高 |
| `aspect` | `string` | 否 | `"16:9"` | `"W:H"` 正数比值（如 `"16:9"`, `"9:16"`, `"1:1"`, `"4:3"`, `"2.39:1"`） | 与 `preset` 配合指定画幅比例 |

### 3.3 素材表（`assets.<asset_id>`）

Draft v1 采用 **100% 纯路径制（Pure Path-Based）**（不支持草稿内联 `inline_effect` 或内联 `svg` XML）。值可以是**相对 POSIX 路径字符串简写**，也可以是**对象**：

| 字段 | 类型 | 必填 | 默认值 | 取值范围 / 枚举 | 说明 |
|---|---|---|---|---|---|
| `path` | `string` | **是**（对象形态） | — | 非空相对 POSIX 路径（禁止 `/` 开头、`\`、`盘符:`） | 相对 `resource_root` 的路径。`kind == "media"` 时同时支持常规媒体文件（允许 `../`）、`.svg`/`.lot` 矢量文件、`.yafx` 归档包以及**开发期裸目录特效包**（必须位于 `resource_root` 内且含 `manifest.json` 或 `package.json`，禁止 `..` / 符号链接逃逸，支持 `FsStamp -> reload_from_path() -> SHA-256` 自动热重载）；`font` / `subtitle` 必须指向常规文件 |
| `kind` | `string \| null` | 否 | `"media"` | `"media"`, `"font"`, `"subtitle"` | 素材类别；`media` 涵盖音视频/图片/矢量/`.yafx`/裸目录特效包；字体与外置字幕需显式声明 |
| `font_family` | `string \| null` | 否 | `null` | — | 可选逻辑字体族名（`kind == "font"`） |
| `face_index` | `integer \| null` | 否 | `0` | `[0, 4294967295]` | `.ttc`/`.otc` 字体集合内的子字面索引（`kind == "font"`） |
| `license_ack` | `boolean \| null` | 否 | `false` | `true` / `false` | 显式确认已持有效商业字体授权（`kind == "font"`，用于抑制 `font_license_warning`） |
| `language` | `string \| null` | 否 | `null` | BCP-47 标签（如 `"zh-Hans"`, `"en"`） | 外置字幕语言标签（`kind == "subtitle"`） |
| `idt` | `object \| null` | 否 | `null` | — | 素材级输入色彩变换（3D LUT） |
| `idt.lut` | `string` | **是**（有 `idt` 时） | — | 相对 POSIX 路径（`.cube`） | 3D LUT 文件相对路径 |
| `idt.output_transfer` | `string \| null` | 否 | `unspecified` | `"linear"`, `"bt709"`, `"rec709"`, `"bt1886"`, `"sdr"`, `"srgb"`, `"pq"`, `"hlg"` | LUT 输出传递函数 |
| `idt.output_primaries` | `string \| null` | 否 | `unspecified` | `"bt709"`, `"rec709"`, `"bt601"`, `"display_p3"`, `"p3"`, `"bt2020"`, `"rec2020"`, `"aces_ap0"`, `"aces_ap1"`, `"acescg"` | LUT 输出色域 |
| `color_override` | `object \| null` | 否 | `null` | — | 纯元数据色彩标签覆写（修正缺失/错误的 `nclx`） |
| `color_override.primaries` | `string \| null` | 否 | `unspecified` | 同 `idt.output_primaries` | 覆写色域 |
| `color_override.transfer` | `string \| null` | 否 | `unspecified` | 同 `idt.output_transfer` | 覆写传递函数 |
| `color_override.matrix` | `string \| null` | 否 | `unspecified` | `"bt709"`, `"rec709"`, `"bt601"`, `"bt2020"`, `"bt2020_ncl"`, `"identity"`, `"rgb"` | 覆写 YCbCr 矩阵 |
| `color_override.range` | `string \| null` | 否 | `unspecified` | `"limited"`, `"tv"`, `"video"`, `"full"`, `"pc"` | 覆写量化范围 |

### 3.4 轨道（`tracks[]`）与片段（`tracks[].clips[]`）

#### Track

| 字段 | 类型 | 必填 | 默认值 | 取值范围 / 枚举 | 说明 |
|---|---|---|---|---|---|
| `id` | `string` | **是** | — | 非空，全草稿唯一 | 轨道 ID（用于 `params.tracks`、`matte` 等引用键） |
| `name` | `string \| null` | 否 | `null` | 任意字符串 | 可选人类可读轨道显示名（如 `"主画面"`、`"动效图表"`、`"中文字幕"`），用于时间轴 UI 展示，不改变 `id` 引用语义 |
| `kind` | `string` | **是** | — | `"video"`, `"audio"`, `"subtitle"` | 轨道类型；`subtitle` 轨走 Post-ODT 叠加与软/旁挂导出，支持可选 `language` / `default` / `forced` / `sdh` / 外置 `asset` / `offset_ms` / `source_in_ms` |
| `clips` | `array<Clip>` | 否 | `[]` | — | 片段列表（解析后按 `(start, end, id)` 规范排序） |
| `transitions` | `array<Transition>` | 否 | `[]` | 仅 `video` 轨有效 | 声明式转场列表 |
| `matte` | `object \| null` | 否 | `null` | 仅 `video` 轨有效：`{ "track": string }` 或 `{ "from_effect": string }` + 可选 `"port": int \| string`、`"mode": "alpha" \| "inv_alpha" \| "luma" \| "inv_luma"` | 跨轨遮罩源；支持直接引用另一条视频轨或某多出口特效实例（`from_effect`）的命名/索引端口（如 `"port": "mask"`），内置联合 3 色 DFS 环路检测（`MATTE_DEPENDENCY_CYCLE`） |
| `guide` / `adjustment` | `boolean` | 否 | `false` | 仅 `video` 轨有效，互斥 | `guide: true` 隐身遮罩辅助轨；`adjustment: true` 调节层轨道 |
| `effects` | `array<ClipEffect>` | 否 | `[]` | 仅 `video` 轨（含 `adjustment: true` 调节层）有效 | 整轨/调节层滤镜链（支持 `.yafx`、`builtin: "color_grade"` 与 `builtin: "clahe"`） |

#### Clip

| 字段 | 类型 | 必填 | 默认值 | 取值范围 / 枚举 | 说明 |
|---|---|---|---|---|---|
| `id` | `string` | **是** | — | 非空，同轨唯一（推荐全草稿唯一） | 片段 ID |
| `type` | `string` | **是** | — | `"video"` / `"image"` / `"text"` / `"graphic"` / `"adjustment"`（video 轨）；`"audio"`（audio 轨）；`"text"`（subtitle 轨） | 片段媒体类型，必须与所属轨道 `kind` 匹配；`"graphic"` 为 0 输入统一图形/程序化生成源（支持 `.svg`/`.lot`/`.yafx`/裸目录特效包，包 manifest 仍使用 `"kind": "generator"`，同时 100% 向后兼容 `"image"` `.svg` 与 `"video"` `.json`）；`"text"` 片段支持 `text`、`font_asset`、`font_family`、`words[]`，无需 `asset` 与 `source` |
| `asset` | `string` | `video`/`audio`/`image`/`graphic` **必填** | `text`/`adjustment` 省略 | `assets{}` 键（`graphic` 亦支持逻辑 `package_id`） | 引用的素材 ID |
| `layer` | `integer` | 否 | video 轨为轨道下标；audio 轨为 `0` | `[0, 4294967295]` | 合成 z-order 层级 |
| `timeline` | `object` | **是** | — | `{ "start": int >= 0, "end": int > start }` | 时间线区间 `[start, end)`（ms） |
| `source` | `object` | `video`/`audio` **必填** | `image`/`text` 省略 | `{ "in": int >= 0 }`（兼容忽略旧 `out`） | 源素材起点（ms） |
| `speed` | `number` | 否 | `1.0` | `> 0.0`（推荐 `[0.25, 4.0]`，超出范围报 warning） | 播放倍速（`image` 忽略） |
| `reversed` | `boolean` | 否 | `false` | `true` / `false` | 是否倒放（`image` 忽略） |
| `preserve_pitch` | `boolean` | 否 | `true` | `true` / `false` | 变速时是否启用 Signalsmith Stretch 保音高变速（支持 `0.1x–8.0x`，`> 8.0x` 自动静音；`image` 忽略） |
| `has_audio` | `boolean` | 否 | `true` | `true` / `false`（仅 `video` 片段有效） | 是否输出视频内嵌音频；音画分离时置 `false` |
| `effects` | `array<ClipEffect>` | 否 | `[]` | 仅 `video` 轨有效；项为 `{ "id", "asset", "start"?: uint32, "end"?: uint32, "kind"?: "filter" }`、`{ "id", "builtin": "color_grade", "lut"?: string }` 或 `{ "id", "builtin": "clahe" }` | 片段视觉特效算子链（数组顺序即执行顺序，推荐 `chroma_key.yafx` → `clahe` → `color_grade`），`id` 在片段内唯一；`"builtin"` 与 `"asset"` 互斥，`"lut"` 仅用于 `"color_grade"`。`builtin: "clahe"` 支持 L1 可关键帧参数 `clip_limit`（默认 `2.0`，`[1.0, 10.0]`）、`tiles_x`/`tiles_y`（默认 `8`，`[2, 16]`）、`strength`（默认 `0.5`，`[0.0, 1.0]`，`<= 0` 短接）、`global_blend`（默认 `0.25`，`[0.0, 1.0]`）。`text` 片段可附带 0-based UTF-32 码点半开区间 `[start, end)`（`end > start`）挂接局部 `.yafx`（仅支持 `filter`），L1 参数与关键帧统一绑定至 `params.effects[id]` |

### 3.5 转场（`tracks[].transitions[]`，仅视频轨）

| 字段 | 类型 | 必填 | 默认值 | 取值范围 / 枚举 | 说明 |
|---|---|---|---|---|---|
| `id` | `string` | **是** | — | 非空，全草稿转场唯一 | 转场实例 ID（供 `params.effects[id]` 绑定） |
| `from_clip` | `string` | **是** | — | 同轨已存在 `clip.id` | 切出片段 ID |
| `to_clip` | `string` | **是** | — | 同轨已存在 `clip.id`，且 `!= from_clip` | 切入片段 ID（需逻辑相邻：`from.end == to.start`） |
| `duration` | `integer` | **是** | — | `>= 1`（ms） | 转场交叠时长（ms） |
| `asset` | `string \| null` | 否 | `null` | `assets{}` 键（外部 `.yafx`）或已注册逻辑 `package_id` | 外部 `.yafx` 转场资源包（省略或包无效时执行硬切兜底） |
| `alignment` | `number \| null` | 否 | `0.5` | `[0.0, 1.0]` | 剪辑点在转场窗口内的比例（仅 `handle` 模式生效） |
| `layout` | `string \| null` | 否 | `"handle"` | `"handle"`, `"ripple"` | 展开策略：`handle` 借余量不改总长，`ripple` 后续左移 |
| `overflow` | `string \| null` | 否 | `"freeze_edge"` | `"freeze_edge"`, `"transparent"`, `"loop"` | `handle` 超出源素材边界时的解码越界策略 |

### 3.6 热更参数表（`params`）

#### `params.tracks.<track_id>`

| 字段 | 类型 | 默认值 | 取值范围 | 说明 |
|---|---|---|---|---|
| `volume` | `AnimDouble` | `1.0` | `>= 0.0`（负值被钳制为 `0.0`） | 整轨音频增益 |
| `mute` | `boolean \| null` | `false` | — | 整轨静音开关 |
| `text_style` | `object \| null` | `null` | 仅 `subtitle` 轨 | 整轨默认字幕样式（字体/字号/描边/阴影/底框/对齐/方向等，可被片段覆写） |
| `subtitle_position` | `object \| null` | `null` | 仅 `subtitle` 轨 | 安全区九宫格定位（`anchor_preset` / `margin_x` / `margin_y` / `offset_x` / `offset_y`） |

#### `params.clips.<clip_id | track_id/clip_id>`

> 键查找优先级：先匹配显式作用域键 `"track_id/clip_id"`，再匹配扁平 `"clip_id"`；孤儿键静默忽略。
> 轨道文字（`video` 轨上的 `type: "text"` 片段）与 `video`/`image` 片段共用全部几何与透明度关键帧属性（`x`/`y`/`scale`/`scale_x`/`scale_y`/`rotation`/`anchor_x`/`anchor_y`/`opacity`/`crop_*`/`flip_x`/`flip_y`/`blend_mode`）。

| 字段 | 类型 | 默认值 | 适用域 | 取值范围 / 枚举 | 说明 |
|---|---|---|---|---|---|
| `x`, `y` | `AnimDouble` | `0.0` | video 轨 | 有限实数 | 归一化画布平移（编译期乘以 `canvas.width` / `canvas.height`）。注意：`video`/`image` 片段放大（`scale > 1.0`）时需配合 `x = -(scale - 1.0) * 0.5`、`y = -(scale - 1.0) * 0.5` 保持画面居中；`text` 片段 `x=0, y=0` 即画布中心；转场期间各输入片段独立保留自身 `transform`/`crop`/`opacity`，转场前后零拉伸、零跳变 |
| `scale` | `AnimDouble` | `1.0` | video 轨 | 有限实数 | 等比缩放语法糖，展开至 `scale_x`/`scale_y`（单轴字段可覆盖） |
| `scale_x`, `scale_y` | `AnimDouble` | `1.0` | video 轨 | 有限实数 | 独立水平/垂直缩放 |
| `rotation` | `AnimDouble` | `0.0` | video 轨 | 有限实数（度） | 顺时针旋转角度 |
| `anchor_x`, `anchor_y` | `AnimDouble` | `0.5` | video 轨 | 推荐 `[0.0, 1.0]` | 归一化源画面锚点（默认中心 `0.5`） |
| `flip_x`, `flip_y` | `boolean \| null` | `false` | video 轨 | — | 水平 / 垂直镜像翻转 |
| `opacity` | `AnimDouble` | `1.0` | video 轨 | 推荐 `[0.0, 1.0]` | 不透明度 |
| `crop_left`, `crop_right` | `AnimDouble` | `0.0` | video 轨 | `[0.0, 1.0)` 且 `crop_left + crop_right < 1.0` | 左/右裁剪比例 |
| `crop_top`, `crop_bottom` | `AnimDouble` | `0.0` | video 轨 | `[0.0, 1.0)` 且 `crop_top + crop_bottom < 1.0` | 上/下裁剪比例 |
| `blend_mode` | `string \| null` | `"source_over"` | video 轨 | `"normal"`, `"source_over"`, `"add"`, `"multiply"`, `"screen"`, `"overlay"`, `"soft_light"` | 混合模式（`"normal"` 等价于 `"source_over"`） |
| `sizing_mode` | `string \| null` | 智能默认（`null`） | video 轨 | `"native_size"`, `"fit_canvas"` | 显式指定图层适配模式；省略或 `null` 时优先读取生成器 `package.json` 的可选 `"sizing"` 字段，其次对 `.svg`/`.lot`/带 `manifest.view_box` 的生成器默认 `native_size`，其余默认 `fit_canvas`（带 `view_box` 的生成器在 `fit_canvas` 下按固有宽高比等比光栅化并居中适配，无拉伸变形） |
| `vector_style` | `object \| null` | `null` | `graphic` / 矢量贴纸 | `trim_start` / `trim_end` / `trim_offset`（`AnimDouble`）+ `global` / `overrides["#id"]`（`fill`/`stroke`/`stroke_width`/`opacity`/`visible`） | 声明式 SVG 描边生长与按 `#id` 动态改色关键帧（仅允许在 L1 声明） |
| `args` | `object<string, AnimValue \| json>` | `{}` | `graphic` 片段 | 命名参数表，支持标准 `AnimValue` 以及不可插值的结构化 `{"type": "json", "value": ...}`（无损往返） | 图形/程序化生成业务参数（如 Lua 5.4 图表数据数组、标题文案、配色等） |
| `volume` | `AnimDouble` | `1.0` | 非 `image` / `graphic` | `>= 0.0` | 片段音量增益 |
| `mute` | `boolean \| null` | `false` | 非 `image` | — | 片段静音开关 |
| `fade_in` | `integer \| null` | `0` | 非 `image` | `>= 0`（ms） | 音频淡入时长（对应 C++ `fade_in_ms`） |
| `fade_out` | `integer \| null` | `0` | 非 `image` | `>= 0`（ms） | 音频淡出时长（对应 C++ `fade_out_ms`） |
| `text_style` | `object \| null` | `null` | `text` 片段 | 含 `font_asset`/`font_size`/`color`/`stroke_*`/`shadow_*`/`background_*`/`spans[]`/`animators[]` | 轨道文字与字幕片段样式与局部富文本/逐字动效（完整规范见 [subtitle_and_font_design.md](subtitle_and_font_design.md)） |

#### `params.effects.<effect_id | transition_id>`

| 字段 | 类型 | 默认值 | 说明 |
|---|---|---|---|
| `bypass` | `boolean \| null` | `false` | 旁路开关（直通，不破坏 L2 拓扑） |
| `args` | `object<string, AnimValue>` | `{}` | 命名参数表，键非空；值为 `null` 时移除该参数 |

### 3.7 关键帧动画语法（`AnimDouble` 与 `AnimValue`）

- **`AnimDouble`**（用于 `params.tracks` / `params.clips` 数值属性）：
  - 静态常量：直接写有限数字，例如 `"opacity": 0.85`。
  - 关键帧曲线：`{ "keyframes": [ { "t": 0, "v": 0.0, "easing": "ease_in_out" }, { "t": 1000, "v": 1.0 } ] }`。
- **`AnimValue`**（用于 `params.effects.*.args.*`）：
  - 支持直接字面量（`number` / `boolean` / `string` / `[x,y]` / `[x,y,z]` / `[x,y,z,w]`）自动推断类型；
  - 或显式包装对象：`{ "type": "<AnimValueType>", "value": ... }` / `{ "type": "<AnimValueType>", "keyframes": [...] }`。
  - 9 种类型名：`f64`(`float`/`double`), `i64`(`int`/`int64`), `bignumber`(`big_number`), `bool`(`boolean`), `vec2`, `vec3`, `vec4`, `rgba`(`color_rgba`/`color`), `string`。
- **关键帧时间与缓动字段**：
  - `t`（必填，有限数）：时间戳必须**单调非递减**（clip/track 参数单位为 ms；transition 参数为归一化进度 `[0.0, 1.0]`）。
  - `v`（必填）：该时刻的值。
  - `easing`（别名 `interp`，默认 `"linear"`）：`"linear"` | `"hold"` | `"ease_in"` | `"ease_out"` | `"ease_in_out"` | `"bezier"` | `"handles"`。
  - `ease`（`bezier` 模式）：4 元素有限数数组 `[x1, y1, x2, y2]`。
  - `in_handle` / `out_handle`（`handles` 模式）：2 元素有限数数组 `[dt, dv]`。
  - `mode`：类型专属插值模式（`rgba` 支持 `"linear_rgba"`/`"oklab"`/`"hsv"`/`"srgb"`；`string` 支持 `"hold"`/`"prefix"`/`"edit"`/`"lex"`；`i64` 支持 `"linear"`/`"hold"`）。

---

## 4. 典型功能示例

### 4.1 语义化竖屏画布 + 混合模式 + 变速不变调（`preserve_pitch`）

```json
{
  "version": 1,
  "canvas": { "preset": "1080p", "aspect": "9:16" },
  "assets": {
    "bg": "media/street.mp4",
    "light_leak": "media/flare.mp4",
    "voice": "media/narration.m4a"
  },
  "tracks": [
    {
      "id": "v-bg",
      "kind": "video",
      "clips": [
        {
          "id": "bg-1",
          "type": "video",
          "asset": "bg",
          "has_audio": false,
          "timeline": { "start": 0, "end": 6000 },
          "source": { "in": 0 }
        }
      ]
    },
    {
      "id": "v-fx",
      "kind": "video",
      "clips": [
        {
          "id": "flare-1",
          "type": "video",
          "asset": "light_leak",
          "has_audio": false,
          "timeline": { "start": 1000, "end": 5000 },
          "source": { "in": 0 }
        }
      ]
    },
    {
      "id": "a-voice",
      "kind": "audio",
      "clips": [
        {
          "id": "vo-1",
          "type": "audio",
          "asset": "voice",
          "speed": 1.25,
          "preserve_pitch": true,
          "timeline": { "start": 0, "end": 6000 },
          "source": { "in": 0 }
        }
      ]
    }
  ],
  "params": {
    "clips": {
      "flare-1": {
        "blend_mode": "screen",
        "opacity": {
          "keyframes": [
            { "t": 0, "v": 0.0, "easing": "ease_in_out" },
            { "t": 1000, "v": 0.85, "easing": "linear" },
            { "t": 4000, "v": 0.0 }
          ]
        }
      },
      "vo-1": {
        "volume": 1.0,
        "fade_in": 200,
        "fade_out": 400
      }
    }
  }
}
```

### 4.2 素材级色彩管理（`idt` 3D LUT + `color_override`）

```json
{
  "version": 1,
  "canvas": { "width": 1920, "height": 1080 },
  "assets": {
    "dlog_cam": {
      "path": "media/drone_dlogm.mov",
      "idt": {
        "lut": "luts/dlogm_to_rec709.cube",
        "output_transfer": "bt709",
        "output_primaries": "bt709"
      }
    },
    "untagged_clip": {
      "path": "media/legacy_capture.mp4",
      "color_override": {
        "primaries": "bt709",
        "transfer": "bt709",
        "matrix": "bt709",
        "range": "limited"
      }
    }
  },
  "tracks": [
    {
      "id": "v1",
      "kind": "video",
      "clips": [
        {
          "id": "c1",
          "type": "video",
          "asset": "dlog_cam",
          "timeline": { "start": 0, "end": 4000 },
          "source": { "in": 0 }
        },
        {
          "id": "c2",
          "type": "video",
          "asset": "untagged_clip",
          "timeline": { "start": 4000, "end": 8000 },
          "source": { "in": 0 }
        }
      ]
    }
  ]
}
```

### 4.3 轨道文字关键帧动画 + 局部/整段 `.yafx` 叠加 + 外置字幕轨

完整实测示例见 [`tests/data/drafts/26-preview-text-yafx-and-subtitle-720p.json`](../tests/data/drafts/26-preview-text-yafx-and-subtitle-720p.json)。核心片段结构如下：

- 在 L2 `clip.effects[]` 中，带 `"start"` / `"end"`（0-based UTF-32 码点区间 `[11, 15)`）的局部 `.yafx`（`fx_neon_fire`）可与省略 `start`/`end` 的整段 `.yafx`（`fx_retro_prism`）直接叠加；
- 在 L1 `params.clips["v-fx-text/c-fx-title"]` 中，可为 `text` 片段直接配置 `x`/`y`/`scale`/`rotation`/`opacity` 关键帧动画，并在 `params.effects` 中为局部/整段 `.yafx` 参数绑定关键帧：

```json
{
  "tracks": [
    {
      "id": "v-fx-text",
      "kind": "video",
      "clips": [
        {
          "id": "c-fx-title",
          "type": "text",
          "layer": 1,
          "timeline": { "start": 0, "end": 3000 },
          "text": "YAFX PRISM NEON TITLE",
          "font_asset": "font_bold",
          "effects": [
            { "id": "fx_title_neon", "asset": "fx_neon_fire", "start": 11, "end": 15 },
            { "id": "fx_title_prism", "asset": "fx_retro_prism" }
          ]
        }
      ]
    },
    {
      "id": "sub-srt",
      "kind": "subtitle",
      "language": "en",
      "default": true,
      "asset": "srt_en"
    }
  ],
  "params": {
    "clips": {
      "v-fx-text/c-fx-title": {
        "x": 0.0,
        "y": { "keyframes": [{ "t": 0, "v": -0.30, "easing": "ease_out" }, { "t": 550, "v": -0.22 }] },
        "scale": { "keyframes": [{ "t": 0, "v": 0.72, "easing": "ease_out" }, { "t": 550, "v": 1.08 }] },
        "rotation": { "keyframes": [{ "t": 0, "v": -3.5, "easing": "ease_out" }, { "t": 600, "v": 0.0 }] },
        "opacity": { "keyframes": [{ "t": 0, "v": 0.0, "easing": "ease_out" }, { "t": 450, "v": 1.0 }] },
        "text_style": { "font_size": 52, "color": "#FFFFFFFF" }
      }
    },
    "effects": {
      "fx_title_neon": {
        "bypass": false,
        "args": {
          "intensity": {
            "type": "f64",
            "keyframes": [{ "t": 0.0, "v": 1.3, "easing": "ease_in_out" }, { "t": 0.5, "v": 2.3 }]
          }
        }
      }
    }
  }
}
```

### 4.1 内建单 Pass 调色节点（`builtin: "color_grade"`）

片段、轨道与调节层（`adjustment: true`）的 `effects[]` 有序数组除引用 `.yafx` 资产（`"asset"`）外，还支持声明内建单 Pass 调色节点（`"builtin": "color_grade"`，与 `"asset"` 互斥；数组位置即相对 `chroma_key.yafx` / `vignette.yafx` 的精确执行顺序）：

- **L2**：`{ "id": "fx_grade", "builtin": "color_grade", "lut": "lut_match" }`（`"lut"` 可选，引用 L3 `assets` 中的 `.cube` 文件）；
- **L1 `params.effects.<id>.args`**（9 个可选参数，未设置/恒等自动跳过，全未启用时 0-Pass 短路；数值与 `vec3` 均支持局部 ms 关键帧）：
  - `wb_gain`（`vec3`，默认 `[1, 1, 1]`）、`in_black`（`0.0`）、`in_white`（`1.0`）、`gamma`（`1.0`）、`out_black`（`0.0`）、`out_white`（`1.0`）、`lut_space`（`"srgb"` 默认 | `"bt709"` | `"acescct"` | `"linear"`）、`lut_intensity`（`1.0`）、`intensity`（`1.0`）。

---

## 5. AI Agent 常见校验错误与修复速查表

`validate_draft_json()` 返回的每条 `ValidationIssue` 均包含 `severity`、`path`（RFC 6901 JSON Pointer）、`code`、`message` 和 `hint`。AI Agent 可按 `code` 与 `path` 精准定位并定点修复：

| 错误码 (`code`) | 级别 | 典型 JSON Pointer | 原因 | 修复方式 |
|---|---|---|---|---|
| `JSON_SYNTAX_ERROR` | error | `/` | JSON 语法错误（缺括号、尾逗号、未闭合引号） | 按报错字节偏移修复 JSON 语法 |
| `MISSING_CANVAS` / `MISSING_CANVAS_SIZE` | error | `/canvas` | 缺少 `canvas` 或既无 `width`+`height` 又无 `preset` | 补充 `{"width": 1920, "height": 1080}` 或 `{"preset": "1080p", "aspect": "16:9"}` |
| `INVALID_CANVAS_DIMENSION` | error | `/canvas/width` | `width` 或 `height` 非正整数或超过 `uint32` 上限 | 改为 `>= 1` 的正整数（推荐偶数） |
| `INVALID_CANVAS_PRESET` | error | `/canvas/preset` | 不支持的预设名 | 仅使用 `480p` / `720p` / `1080p` / `1440p` / `2k` / `2160p` / `4k` |
| `INVALID_CANVAS_ASPECT` | error | `/canvas/aspect` | 画幅比格式非法或包含非正数 | 使用 `"W:H"` 正数比值格式，如 `"16:9"`、`"9:16"` |
| `MISSING_TRACKS` / `INVALID_TRACKS_TYPE` | error | `/tracks` | 缺少 `tracks` 或其值不是数组 | 提供数组 `"tracks": [...]` |
| `DUPLICATE_TRACK_ID` | error | `/tracks/1/id` | 存在重复的轨道 ID | 为每条轨道分配全草稿唯一的 `id` |
| `DUPLICATE_CLIP_ID` | error | `/tracks/0/clips/1/id` | 同轨道内片段 ID 重复 | 为轨道内每个片段分配唯一 `id`（推荐全草稿唯一） |
| `INVALID_CLIP_TYPE` | error | `/tracks/0/clips/0/type` | 片段 `type` 与轨道 `kind` 不匹配 | `video` 轨允许 `video`/`image`/`text`；`audio` 轨仅允许 `audio`；`subtitle` 轨仅允许 `text` |
| `DANGLING_ASSET_REF` | error | `/tracks/0/clips/0/asset` | 片段引用了未在 `assets{}` 声明的素材 ID | 在顶层 `assets` 中补充对应键值或修正 `clip.asset` |
| `INVALID_ASSET_PATH` | error | `/assets/a1/path` | 使用了绝对路径、Windows 反斜杠、盘符、`..` 穿越或符号链接逃逸出 `resource_root` | 改为 `resource_root` 内的相对 POSIX 路径（如 `"media/a.mp4"` 或 `"effects/bar_chart"`） |
| `INVALID_EFFECT_DIRECTORY` | error | `/assets/fx1` | `path` 指向目录，但目录内缺少 `manifest.json` 或 `package.json` | 补全特效包清单文件或改为指向常规媒体/`.yafx` 文件 |
| `ASSET_FILE_NOT_FOUND` | error | `/assets/a1/path` | 开启 `check_asset_files` 时文件或目录不存在 | 检查 `resource_root` 与相对路径拼写 |
| `MATTE_DEPENDENCY_CYCLE` | error | `/tracks/0/matte/from_effect` | 跨轨 `matte.track` / `matte.from_effect` 形成自环或有向环路 | 打破视频轨道间的环形遮罩依赖 |
| `NON_ANIMATABLE_JSON_PARAM` | error | `/params/clips/c1/args/series/keyframes` | 在 `"type": "json"` 结构化参数中使用了 `keyframes` | 改用静态 `"value"`（或直接传递 JSON 对象/结构化数组） |
| `INVALID_TIMELINE_START` / `INVALID_TIMELINE_END` | error | `/tracks/0/clips/0/timeline/end` | `start < 0` 或 `end <= start` | 确保 `start >= 0` 且 `end > start`（整数 ms） |
| `INVALID_SOURCE_IN` | error | `/tracks/0/clips/0/source/in` | `video`/`audio` 片段缺少 `source.in` 或 `< 0` | 补充非负整数 `"source": {"in": 0}` |
| `INVALID_SPEED` | error | `/tracks/0/clips/0/speed` | `speed` 非数字、非有限或 `<= 0` | 设置正数倍速（如 `0.5`、`1.0`、`2.0`） |
| `SPEED_OUT_OF_RECOMMENDED_RANGE` | warning | `/tracks/0/clips/0/speed` | `speed < 0.25` 或 `speed > 4.0` | 建议调整至 `[0.25, 4.0]` 以保证音频保音高变速（Time-Stretch）质量与解码流畅度 |
| `INVALID_CROP_HORIZONTAL` / `INVALID_CROP_VERTICAL` | error | `/params/clips/c1/crop_left` | `crop_left + crop_right >= 1.0` 或 `crop_top + crop_bottom >= 1.0` | 减小裁剪比例使对边之和严格 `< 1.0` |
| `INVALID_BLEND_MODE` | error | `/params/clips/c1/blend_mode` | 未知混合模式字符串 | 改为 `normal` / `source_over` / `add` / `multiply` / `screen` / `overlay` / `soft_light` |
| `KEYFRAME_TIME_DECREASING` | error | `/params/clips/c1/opacity/keyframes/1/t` | 关键帧时间戳 `t` 出现倒退（`t[i] < t[i-1]`） | 按时间戳 `t` 升序排列 `keyframes[]` |
| `INVALID_EASING` | error | `/params/clips/c1/x/keyframes/0/easing` | 未知缓动曲线名 | 改为 `linear` / `hold` / `ease_in` / `ease_out` / `ease_in_out` / `bezier` / `handles` |
| `SPAN_EFFECTS_NOT_ALLOWED_IN_L1` | error | `/params/clips/c1/text_style/spans/0/effects` | 在 L1 `spans[]` 中声明了局部 `.yafx` 特效 | 移至 L2 `clip.effects[]` 并通过 `[start, end)` 指定 UTF-32 码点区间 |
| `INVALID_EFFECT_SPAN` | error | `/tracks/1/clips/0/effects/0` | 非 `text` 片段使用了 `start`/`end`，或区间不满足 `end > start` | 仅在 `text` 片段使用局部特效区间，并保证 `0 <= start < end` |

---

## 6. C++ 校验器接入示例

```cpp
#include "yacut/draft/draft_validator.hpp"

yacut::draft::ValidationOptions opts;
opts.resource_root = "/path/to/project";
opts.check_asset_files = true;

const yacut::draft::ValidationReport report =
    yacut::draft::validate_draft_json(json_text, opts);

if (!report.ok()) {
  for (const auto& issue : report.issues) {
    // issue.severity / issue.path / issue.code / issue.message / issue.hint
  }
}
```
