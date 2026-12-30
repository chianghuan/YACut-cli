# YACut 轻量热重载审片台（Live Preview & Inspector）需求文档

> **定位**：面向 AI Agent 协同剪辑的轻量桌面审片与检视器（Review & Tweak Viewer），与无头 `yacut` CLI 配合构成 **“AI 编排与改草稿 + 人类实时看片与精准反馈”** 的完整闭环。
>
> **状态**：Review Deck Web 审片台核心闭环已落地（`yacut preview` + `yacut preview-server` + `YACut-plugin/review-deck`，2026-12-31，已补齐 `get_clip_bounds` 时间轴悬停 OBB 选框、轨道 `guide`/`matte` 元数据与 `GET /api/waveform` 真实音频波形）；画布点击 `hit_test` 拾取、桌面原生 `--watch` 与 A/B 对比待按期补齐  
> **关联基线**：[`apps/yacut_cli/preview_server/`](../apps/yacut_cli/preview_server/)、[`apps/preview_common/preview_host.hpp`](../apps/preview_common/preview_host.hpp)、[`apps/macos_preview/main.cpp`](../apps/macos_preview/main.cpp)、[`apps/windows_preview/main.cpp`](../apps/windows_preview/main.cpp)、[`docs/roadmap.md`](roadmap.md)

---

## 1. 产品定位与边界（Non-Goals）

YACut 审片端**不做传统重型非线性剪辑器（NLE）**，而是聚焦于以不到完整 NLE **5%** 的界面复杂度，把 YACut 原生 Metal / Vulkan 硬解直通、HDR 监视器直通、`DraftDocument` 热更新与 `hit_test` 能力转化为极致的 AI 协同审片体验。

### 明确的非目标（坚决不做）
- ❌ 多轨时间线拖拽重排、吸附、轨道裁切、拼接或嵌套复合片段编辑 UI（注：只读浏览/检视用的多轨缩略图时间轴已用于 Scrub 与点击批注，但不提供 NLE 剪辑操作）；
- ❌ 关键帧曲线编辑器（Value Graph / Speed Graph GUI）；
- ❌ 复杂调色色轮面板、资产库管理面板。

> 所有复杂编排与修改交由 **AI Agent + 结构化 `draft.json` / `yacut` CLI** 完成；审片台只负责 **“毫秒级看到改动、精准定位问题、零摩擦把修改意见交回给 AI”**。

---

## 2. 现有能力基线（可直接复用）

当前桌面预览与引擎底座已具备以下能力，新需求应最大限度复用、避免重复造轮子：

| 已有能力 | 所在模块 | 说明 |
| :--- | :--- | :--- |
| **YACut Review Deck（已落地 Web 审片台）** | `apps/yacut_cli/preview_server/` + `YACut-plugin/review-deck/` | 已落地本地零依赖 HTTP/WS `YCFR` 帧流与原生声卡主时钟、多轨只读缩略图时间轴（`ThumbnailService` + `MediaGrabber` L1 内存 LRU / L2 磁盘缓存、`GET /api/waveform` 真实音频波形峰值缓存、轨道 `guide`/`matte` 元数据与蒙版溯源高亮、WS `get_clip_bounds` 时间轴悬停 OBB 选框、可拖拽调节高度、最高 10ms 刻度缩放、点击片段/特效/转场批注）、画布无按钮手势标注（点选图钉/矩形框选/闭合套索）、15 语种 i18n（含区域平台预设名与阿拉伯语 RTL）、实时预览分辨率/帧率切换、后台离线导出弹窗（一级 120fps 帧率选项、预设/编码/格式/字幕模式与旁挂字幕，ProRes 默认 SRT 旁挂）、音量滑杆与静音控制、画布工具栏预留槽位（比例/背景/封面）及「马上修改」AI 闭环 |
| 跨平台公共预览宿主 | `apps/preview_common/preview_host.hpp` | 已抽象 `PreviewOptions`、`ScrubController`、`PreviewActionController`、时间码格式化、后台 MP4 导出与 `dump_plan`，零 OS SDK 依赖 |
| macOS / Windows 原生预览窗口 | `apps/macos_preview/`、`apps/windows_preview/` | 已接入 `Metal EDR` / `Vulkan HDR10·scRGB` 零回读上屏、CoreAudio / WASAPI 硬件主时钟与 Scrub 进度条 |
| 三段式草稿自动降级与热更 | `DraftDocument`、`YACutEditor::load()` / `update_params()` | 支持 L3/L2/L1 自动降级、防假 Diff 规范化、RFC 7396 JSON Merge Patch 播放态热更与暂停态自动刷静帧 |
| 草稿离线字段级校验 | `draft::validate_draft_json()` | 返回 JSON Pointer 路径、错误码与修复建议，适合热重载异常诊断展示 |
| 线程安全包围盒与点击拾取 | `YACutEditor::hit_test()` / `query_clip_bounds()` / `query_layer_bounds()` | 纯 CPU 线程安全几何查询，可直接支撑画布点选拾取 |

---

## 3. 核心需求清单

### 需求总览

| 编号 | 需求模块 | 优先级 | 核心价值 |
| :---: | :--- | :---: | :--- |
| **R1** | 文件监听与毫秒级热重载（`--watch`） | **P0** | AI 改完草稿秒级出画面，保持播放头不重置，类 `vite dev` 体验 |
| **R2** | 精准时间码 / 逐帧步进 / 画布点选拾取 | **P0** | 点画面即知 `clip_id`、坐标和区间，一键复制给 AI 精准修改 |
| **R3** | 审片打点批注（Review Markers） | **P0** | 看片按快捷键记录带时间码与 `clip_id` 的问题清单，一键喂给 AI 修订 |
| **R4** | 审片辅助视图（安全区 / HDR·SDR / A·B 对比） | **P1** | 核验平台裁切遮挡、色彩还原以及 AI 修改前后差异 |
| **R5** | 极简 L1 参数即时微调浮窗（可选） | **P2** | 对文字/颜色/滑杆做轻量直接微调并写回 JSON，免去反复对话 |

---

### R1：文件监听与毫秒级热重载（Watch & Hot-Reload）—— P0

#### 功能要求
1. **启动开关与 CLI 入口**：
   - 预览程序支持 `--watch` 参数（后续可由 `yacut preview <draft.json> --watch` 统一拉起对应平台预览端）；
   - 监听目标 `draft.json` 文件变更（以及后续扩展监听同目录关联的 `.yafx` / 模板参数文件）。
2. **智能分级热更新与状态保留**：
   - 检测到文件变化后做防抖处理（建议 `50–100ms`），读取新内容并先执行 `draft::validate_draft_json()`；
   - 校验通过后根据三段式草稿差异：
     - **仅 L1 `params` 变化**：优先走 `YACutEditor::update_params()` 原位毫秒级热更；
     - **L2/L3 结构变化**：走 `YACutEditor::load()` 原位热复用解码与渲染会话；
   - **强制保留当前审片上下文**：热重载后保持当前 `playhead` 时间点（若超过新总时长则 Clamp 到片尾）、保持暂停/播放状态与静音状态，暂停态自动刷新当前帧。
3. **容错与非阻塞诊断（关键）**：
   - AI 写入过程中可能出现短暂的半截 JSON 或字段校验失败；
   - 遇到 JSON 解析失败或 Schema 校验报错时，**绝对不能崩溃、闪退或黑屏**：保留上一个合法版本的画面与播放状态，仅在窗口顶部/底部叠加非阻塞状态条显示错误摘要与 JSON Pointer 路径，待下次写入合法 JSON 后自动恢复。
4. **同步约束**：
   - 监听回调与热重载状态管理严格遵循 [`.agents/rules/concurrency-sync.md`](../.agents/rules/concurrency-sync.md)，优先使用简单 `std::mutex` 保护热重载队列与状态，避免引入不必要的无锁复杂度。

#### 验收标准
- 外部脚本或 AI 连续多次修改 `draft.json`（含故意写入非法 JSON 再改回合法），预览窗口稳定无崩溃，合法修改在 200ms 内完成画面刷新且播放头位置不丢失。

---

### R2：精准时间码、逐帧步进与画布点选拾取（Click-to-Inspect）—— P0

#### 功能要求
1. **精准时间码与状态 HUD**：
   - 底部轻量 Scrub 进度条旁清晰展示：当前时间码（`HH:MM:SS.mmm`）、当前帧号/总帧数（`Frame 372 / 1800`）、当前帧率与色彩工作空间（如 `60fps · HDR EDR` / `30fps · SDR`）。
2. **逐帧步进播控**：
   - 在现有 `Left` / `Right`（±1s）基础上，补充逐帧步进快捷键（如 `,` / `.` 或 `Shift+Left` / `Shift+Right` 实现 `-1 frame` / `+1 frame`），方便检查切点、转场中段与字幕卡点。
3. **画布只读点选拾取（复用 `hit_test`）**：
   - 鼠标点击（或开启检视模式后悬停/点击）画面区域，将窗口坐标反算至画布坐标后调用 `YACutEditor::hit_test()` 与 `query_clip_bounds()`；
   - 在画面上绘制命中图层的轻量外框（支持重叠图层按 `Tab` 或连续点击在 Z-order 间切换选中），浮显结构化信息卡片：
     - `clip_id`、`track_id` / `layer`、`asset_id`；
     - 当前时间点坐标 `(x, y)`、缩放 `(sx, sy)`、旋转、透明度与归一化包围盒；
     - 片段在时间线上的起止区间 `[start_ms, end_ms]`。
4. **一键复制给 AI**：
   - 提供快捷键（如 `C`）将当前选中片段与时间点复制为标准引用片段到剪贴板，示例：
     ```text
     @12.400s (Frame 372) [clip=title_01, track=v2, range=10.000s..15.000s, pos=(0.50,0.82), scale=(1.00,1.00)]
     ```
   - 严格保持**只读检视**，不引入画布拖拽修改逻辑。

#### 验收标准
- 任意旋转、缩放、裁剪或画中画片段点击命中准确，外框与实际画面对齐，复制到剪贴板的引用信息包含准确时间戳与 `clip_id`。

---

### R3：审片打点批注（Review Markers → 反馈给 AI）—— P0

#### 功能要求
1. **快捷打点与批注**：
   - 审片过程中按快捷键（如 `M`）在当前 `playhead` 打点（可选 `I` / `O` 标定区间 `[start_ms, end_ms]`），弹出极简单行输入框输入自然语言意见（例如：“这里切换太生硬，转场延长 0.5 秒”）；
   - 自动关联当前时间码、帧号、以及 R2 当前选中的 `clip_id`（若有）。
2. **结构化持久化（`.review.json`）**：
   - 批注保存在草稿同目录的 `<draft_stem>.review.json`（原子写入 `.tmp → rename`），结构简洁、便于 AI 直接读取：
     ```json
     {
       "schema": "yacut-review/1",
       "draft": "demo.json",
       "draft_sha256": "...",
       "markers": [
         {
           "id": "m-01",
           "at_ms": 14200,
           "end_ms": null,
           "frame": 426,
           "clip_id": "clip_03",
           "note": "这里切换太生硬，转场延长 0.5 秒",
           "status": "open"
         }
       ]
     }
     ```
3. **进度条标记与快速跳转**：
   - 底部 Scrub 进度条上用圆点/短线标出所有 `open` 状态批注；
   - 支持快捷键（如 `[` / `]`）在批注间快速跳转，并支持一键标记为 `resolved` 或删除。
4. **一键导出 AI 修订指令**：
   - 按快捷键（如 `Shift+C`）将全部 `open` 批注格式化为紧凑文本复制到剪贴板，直接粘贴给 Claude Code / Codex 等 AI 助手批量修改草稿。

#### 验收标准
- 打点、保存、重启预览重新加载 `.review.json`、跳转与导出批注全流程通畅，AI 助手可直接读取 `.review.json` 精准定位时间点与片段。

---

### R4：审片辅助视图（安全区 / 色彩切换 / A·B 对比）—— P1

#### 功能要求
1. **平台安全区参考线（Safe Area Overlay）**：
   - 快捷键（如 `G`）循环切换参考线叠层：关闭 → 通用 Title/Action Safe（80% / 90%）→ 抖音/TikTok 9:16 避让区（右侧互动栏 + 底部文案区）→ B站 16:9 字幕区 → 小红书 3:4 避让区；
   - 纯前端/叠层绘制，不影响实际导出像素。
2. **色彩与通道审片切换**：
   - 快捷键（如 `H`）一键在 **HDR 直通预览** 与 **SDR（BT.2390 软滚降）模拟** 间切换（仅在 HDR 工程下生效）；
   - 快捷键一键开启 **Alpha 透明棋盘格底纹**，用于检查透明贴纸、字幕、Lottie、抠像或带 Alpha 导出前的边缘质量（排查黑边/预乘异常）。
3. **A/B 修改前后对比**：
   - 支持手动冻结当前画面为参考帧 A（或开启 `--watch` 热重载前自动抓取当前时间点的旧版帧作为 A）；
   - 快捷键（如 `\`）一键在 A（修改前）与 B（修改后）之间瞬切，或提供左右分屏滑线对比，直观验收 AI 调色、构图或特效改动。

#### 验收标准
- 安全区叠加与窗口缩放比例严格贴合实际画面区域（含黑边 Letterbox/Pillarbox 扣除），A/B 切换零明显卡顿。

---

### R5（可选）：极简 L1 参数即时微调浮窗（L1 Param Tweaker）—— P2

#### 功能要求
1. **轻量自动表单**：
   - 仅读取当前草稿 L1 `params`（或配套模板的 `params.schema.json`）中的静态标量项（文本、颜色、数值滑杆、布尔开关），自动生成一个可折叠的轻量悬浮面板；
   - 不展示关键帧曲线或轨道拓扑，遇到含关键帧的动态属性标记为“由关键帧驱动（只读）”。
2. **实时预览与安全写回**：
   - 拖动滑杆/改色时直接调用 `YACutEditor::update_params()` 实现无感实时预览；
   - 点击保存（或防抖落盘）时仅按 JSON Merge Patch 更新 `draft.json` 中对应 L1 字段，保持原有字段顺序与未知扩展字段不丢失，并在自写期间记录文件摘要以避开 R1 `--watch` 自触发重载。

---

## 4. 架构分层建议

沿用现有 `apps/preview_common/` 公共宿主 + 薄平台壳子的分层，严控跨平台维护成本：

- **`apps/preview_common/`（零 OS SDK 依赖，双端共享）**：
  - `DraftWatcher`：轮询/事件防抖监听、摘要去重、校验与 L1/L2/L3 差异分发；
  - `InspectorModel`：命中结果格式化、剪贴板引用生成；
  - `ReviewMarkerStore`：`.review.json` 读写、跳转索引与 AI 批注文本导出；
  - `OverlayGeometry`：安全区矩形与选中框坐标计算（含 Letterbox/Pillarbox 映射）；
  - `PreviewAction` 扩展新动作枚举（`step_back_frame` / `step_forward_frame` / `copy_inspect` / `add_marker` / `prev_marker` / `next_marker` / `cycle_safe_area` / `toggle_ab_compare`）。
- **`apps/macos_preview/` & `apps/windows_preview/`（极薄平台适配层）**：
  - 键码映射、鼠标点击坐标透传、原生剪贴板写入、极简叠加层绘制（选中框 / 安全区 / 批注点 / 状态条）与单行批注弹窗。

---

## 5. 分期落地顺序

1. **Phase 1（P0 核心闭环）**：`R1`（`--watch` 热重载 + 容错条）→ `R2`（逐帧步进 + `hit_test` 点选拾取与复制）→ `R3`（`M` 打点批注 + `.review.json` 持久化与导出）。
2. **Phase 2（P1 专业审片）**：`R4`（平台安全区 + HDR/SDR·Alpha 棋盘格切换 + 热重载前自动 A/B 对比）。
3. **Phase 3（P2 按需补齐）**：`R5`（随 YACut Template 规范一并落地的极简 L1 参数浮窗）。
