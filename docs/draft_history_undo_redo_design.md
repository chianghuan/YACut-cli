# YACut 草稿全量快照历史与 Undo/Redo 设计方案（P1-10）

> **状态**：初稿（讨论细化中，2027-01-02）  
> **目标**：为 YACut CLI、SDK 与 Review Deck 提供极简、高可靠、零状态漂移的草稿版本历史与撤销/重做（Undo/Redo）能力，同时为 Review Deck A/B 对比（P1-3）提供统一快照底座。  
> **关联文档**：[next_priorities.md](next_priorities.md) (`P1-10` / `P1-3`) · [draft_v1_design.md](draft_v1_design.md) · [draft_v1_schema_guide.md](draft_v1_schema_guide.md)

---

## 1. 核心设计原则与非目标

### 1.1 已拍板原则
1. **全量 JSON 快照，不做单步编辑命令**：不引入 `SplitClipCommand` / `RippleDeleteCommand` 等单步命令体系与手写逆操作，避免状态漂移与架构膨胀。
2. **不压缩，原样存储**：常规 Draft v1 JSON 仅 `5–30 KB`（500 片段长片约 `200 KB`），50 步未压缩全量快照总计约 `1–10 MB`，换取零编解码依赖、任意版本人类直接可读、可直接 `yacut validate` / `yacut preview open` / `diff`。
3. **`draft.json` 保持 100% 纯净**：绝不向 `draft.json` 注入历史字段，不污染 Draft v1 Schema 与分享/Git 工作流。
4. **复用现有 L1/L2/L3 降级热更**：虽然磁盘存全量 JSON，但 Undo/Redo 加载回 `YACutEditor` 时仍经 `YACutEditor::load(doc)` + `diff_draft_level(prev, next)`，L1 参数撤销依然命中 `< 0.05 ms` 零重建快车道，L2 剪辑撤销保留暖解码器。
5. **精简变化注释（~10 字）**：每条快照携带约 10 字以内的简短说明（支持显式传入，未传时由 `prev_doc` 与 `next_doc` 差异自动归纳），供 Review Deck 与 CLI 一眼识别每一步改了什么。

### 1.2 明确非目标（Non-Goals）
- 不做 RFC 6902 JSON Patch 增量存储与压缩归档；
- 不做多分支非线性历史树（Undo 后再编辑按标准 NLE 习惯截断废弃的 Redo 分支）；
- 不替代 Git 做跨团队合并冲突解决。

---

## 2. 磁盘存储布局与原子性规范

### 2.1 目录位置（方案 A：草稿同级隐藏目录）

```text
<draft_dir>/
├── my_project.json
└── .yacut-history/
    └── my_project/                  # 按草稿 stem 隔离，同目录多草稿互不干扰
        ├── .lock                    # 轻量互斥锁，防止 CLI 与 Review Deck 并发写冲突
        ├── index.json               # 轻量版本索引（唯一可更新文件）
        ├── r0001.json               # 不可变全量草稿快照（写一次永不修改）
        ├── r0002.json
        └── r0003.json
```

> **命名碰撞处理**：若 `<draft_stem>` 含非常规字符或路径过长，规范化为安全目录名（保留可读前缀 + 可选短哈希后缀）；同目录下不同扩展名/不同草稿各自独立子目录。

### 2.2 `index.json` 结构

```json
{
  "version": 1,
  "draft_file": "my_project.json",
  "max_entries": 50,
  "next_rev": 4,
  "cursor": 3,
  "entries": [
    {
      "rev": 1,
      "file": "r0001.json",
      "ts": "2027-01-02T11:30:00Z",
      "sha256": "a1b2c3...",
      "trigger": "open",
      "change_level": "L3",
      "note": "初始版本"
    },
    {
      "rev": 2,
      "file": "r0002.json",
      "ts": "2027-01-02T11:32:15Z",
      "sha256": "d4e5f6...",
      "trigger": "update",
      "change_level": "L1",
      "note": "调整字幕样式与位置"
    },
    {
      "rev": 3,
      "file": "r0003.json",
      "ts": "2027-01-02T11:35:40Z",
      "sha256": "789abc...",
      "trigger": "open",
      "change_level": "L2",
      "note": "新增 2 个片段"
    }
  ]
}
```

### 2.3 原子落盘与淘汰策略
1. **不可变快照写**：先写 `rXXXX.json.tmp` → 落盘 → 原子 `rename` 为 `rXXXX.json`；快照文件一旦落盘永不覆写。
2. **索引与主草稿原子写**：更新 `index.json` 和 Undo/Redo 回写 `draft.json` 均走 `.tmp` → 原子 `rename`，杜绝中途崩盘写坏草稿。
3. **Redo 分支截断**：当 `cursor < entries.back().rev` 时写入新快照，截断 `cursor` 之后的所有条目并删除对应的 `rXXXX.json`。
4. **有界淘汰**：当 `entries.size() > max_entries`（默认 `50`）时，从头部弹出最早条目并删除其 `rXXXX.json`，磁盘占用严格有界。

---

## 3. 快照触发时机、去重与外部编辑保护

### 3.1 触发时机（`open` 存快照 + `update` 存快照）

| 触发源 | 典型入口 | 行为规则 |
| :--- | :--- | :--- |
| **`open` 存快照** | `yacut preview open <draft.json>` / MCP `open_preview` / `YACutEditor::load`（加载文件草稿成功时） | 若草稿校验/解析合法且 SHA-256 与当前 `cursor` 不同，自动写入新快照（`trigger: "open"`）。这样 Agent 每次改完草稿刷新审片台，无需额外命令即自动留下可撤销检查点。 |
| **`update` 存快照** | `YACutEditor::update_params`（含 Review Deck UI 调参/画布拖拽）及显式更新草稿接口 | 变更生效后写入新快照（`trigger: "update"`）。对 Review Deck 高频连续拖拽（如滑块 60Hz 触发），按 `merge_key` + 防抖时间窗合并为 **1 条**快照再落盘，避免刷爆历史栈。 |
| **显式保存（可选）** | `yacut history save <draft.json> [--note "..."]` | 允许脚本/Agent 在任意节点手动打带自定义注释的命名检查点（`trigger: "manual"`）。 |

### 3.2 SHA-256 去重与外部手工编辑零丢失
1. **严格去重**：计算待保存 JSON 内容（规范化或原始字节，见 §6 待细化项）的 SHA-256，若与 `cursor` 指向快照的 `sha256` 一致，直接跳过（no-op）。
2. **外部修改自愈兜底**：
   - 执行 `undo` / `redo` / `restore` 之前，先计算磁盘上当前 `draft.json` 的 SHA-256 并与 `cursor` 快照的 `sha256` 比对；
   - 若**不一致**（说明用户在 VS Code / 脚本等外部手工改过 `draft.json`）：
     - 先将磁盘当前 `draft.json` 自动补录为一条新快照（`trigger: "external"`，`note: "外部修改"` 或自动 diff 摘要），再执行 `undo`！
     - 保证用户刚手工改的内容 **100% 不丢失**，点一次 `redo` 即可立刻找回。

---

## 4. 约 10 字精简变化注释（`note`）

- **来源与语言**：注释主要由 **Agent（或调用方）在触发 `open` / `update` 时显式传入**，语言由 Agent 按当前对话语种自行决定，**不做引擎侧国际化或 `note_code` 映射**。
- **长度规范**：建议控制在 **~10 字左右**（如 `调音量与淡出`、`修复箭头辉光`、`Trim intro`），引擎侧仅做首尾去空白与超长截断（硬上限如 `24` 字符加 `…`）。
- **缺省兜底**：当调用方未传 `note`（例如用户在 Review Deck 直接操作或外部手工编辑）时，引擎用极简规则兜底（首版 `初始版本` / 外部修改 `外部修改` / 或按 L1/L2/L3 变化粗略兜底）。

---

## 5. 外部资产（Effect / 字幕 / 素材）变更的回退方案对比（开放讨论）

由于 Draft v1 采用 **纯路径制**，工作流中 Agent 经常直接修改 `draft.json` 之外的外部文件：
- **高频轻资产**（几 KB – 几 MB）：裸目录特效包（`package.json` / `script.lua` / `shaders/*.frag`）、外挂字幕（`.asr.json` / `.srt` / `.vtt` / `.ass`）、外部矢量（`.svg` / `.lot`）、调色 3D LUT（`.cube`）；
- **大体积二进制素材**（几 MB – 数 GB）：TTS 配音（`.wav` / `.mp3`）、生成封面图（`.png` / `.jpg`）、视频源素材（`.mp4` / `.mov`）。

若快照只存 `draft.json`，当 Agent 原地修改了 `script.lua` 或 `subs.srt` 时，不仅 `draft.json` 哈希不变（不会触发快照），Undo 后画面也无法真正回到旧版本。针对不同目标边界，整理以下 **4 种方案** 供对比决策：

| 方案 | 覆盖目标 | 核心机制 | 磁盘代价 | 回退完整度 | 工程复杂度 |
| :--- | :--- | :--- | :---: | :---: | :---: |
| **方案 1：仅管 `draft.json` + 外部资产指纹告警** | 只回退 `draft.json`，不接管外部文件 | 快照时顺手记录所有引用资产的 `{path, sha256/mtime+size}`；Undo 时若磁盘资产与快照期不一致，输出明确 warning 提示“外部资产已变更” | 几乎为 `0` | 仅拓扑/参数回退；特效代码/字幕改动无法回退 | ★☆☆☆☆ |
| **方案 2：轻资产内容寻址（CAS）自动快照 + 大媒体仅记指纹** *(推荐底座)* | 完整回退 `draft.json` + **所有轻资产**（特效裸目录、字幕、SVG/Lottie、`.cube` LUT），大媒体只记指纹不拷贝 | 在 `.yacut-history/<stem>/blobs/<sha256>` 建内容寻址池（跨版本同内容只存 1 份）：<br>1. 按白名单扩展名 + 单文件上限（如 `<= 4 MB`）收集被 `draft.json` 引用的轻资产（含裸目录内全部文本/配置/小图）；<br>2. 综合指纹 `root_sha256 = sha256(draft.json + asset_manifest)`，**只改 `.lua`/`.frag`/`.srt` 也会自动触发新快照**；<br>3. Undo/Redo 时将 `draft.json` 与差异轻资产一并原子恢复，同时对超限大媒体做指纹一致性告警 | 极小（50 步通常仅增几百 KB – 2 MB，且自动去重） | **99% Agent 创作可一步完整回退**，且兼容裸目录原地热重载 | ★★☆☆☆ |
| **方案 3：Agent 不可变产出物规范（Copy-on-Write 命名）** | 覆盖含 **TTS 配音、AI 生图、转码视频** 在内的所有 Agent 产物 | 引擎零额外拷贝，在 Skill/护栏中约束 Agent 改二进制素材时永不原地覆盖（如写 `work/vo_v2.wav`、`cover_v2.png`），只切换 `draft.json` 中的路径引用 | 随新产出物自然增长，历史快照本身 `0` 拷贝 | **100% 完整回退**（Undo 切回旧 `draft.json` 自动指回 `v1` 文件） | ★☆☆☆☆（靠规范，无引擎负担） |
| **方案 4：工作区级全量快照（独立隐藏 Git / OS CoW）** | 项目目录内**一切文件**（含任意原地覆盖的大视频） | 为工作区维护独立 `.yacut-history/git` 或利用 APFS/ReFS CoW 做目录级快照 | 大视频改动时磁盘易暴涨 | 100% 目录级回退 | ★★★★☆（跨平台/大文件/外部工具依赖重） |

### 推荐组合思路：**方案 2（轻资产 CAS 底座） + 方案 3（大媒体不可变命名规范）**
- **为什么不单选方案 3？** 因为裸目录特效包（`.lua`/`.frag`）和字幕文件在调校期非常依赖**原地修改触发 Review Deck `FsStamp` 毫秒热重载**；如果每次改一行 Shader 都要新建 `effects/arrow_v2/`、`arrow_v3/`，目录会迅速垃圾成堆。用 **方案 2** 接管轻资产，Agent 可以痛快地原地迭代 + 随时完整 Undo/Redo。
- **为什么不单选方案 4？** 大视频/音频原地修改频次极低（且 `AGENTS.md` 本就禁止覆盖原素材）；新生成的 TTS/封面/代理文件走 **方案 3**（版本化文件名），零拷贝代价即可实现 100% 可回退。
- **回退安全边界（方案 2 需细化的细节）**：
  - 裸目录特效包可能新增/删除子文件（如多加了一个 `blur.frag`），还原时应按快照内的目录清单同步清理多出的文件或仅覆盖变更文件？
  - 跨草稿共享同一份 `effects/shared_glow/` 或 `subs.srt` 时，Undo 草稿 A 还原了共享轻资产会影响草稿 B（需考虑：Undo 恢复外部轻资产前默认恢复、还是仅恢复位于项目目录内资产并提示共享影响）。

---

## 6. 代码架构落点与接口草案

### 5.1 分层落点（保持单文件精炼）
- **Draft 层**：`src/yacut/draft/draft_history.{hpp,cpp}`（~350 行，零 `editor` 依赖）
  - `DraftHistoryStore`：`record_snapshot(...)`、`undo(steps)`、`redo(steps)`、`restore(rev)`、`list()`、`current_entry()`
  - `summarize_draft_diff(const DraftDocument& prev, const DraftDocument& next)`：纯函数生成 ~10 字 `note`
- **CLI 层**：`src/yacut/cli/cmd_history.cpp`（~220 行，注册到 `cli_dispatch.cpp` 与 `cmd_info.cpp`）
  - `yacut history list <draft.json> [--limit N] [--json]`
  - `yacut history save <draft.json> [--note "..."] [--json]`
  - `yacut history restore <draft.json> --rev <N> [--json]`
  - `yacut undo <draft.json> [--steps N] [--json]`
  - `yacut redo <draft.json> [--steps N] [--json]`
- **Preview Server / Review Deck 层**：`apps/yacut_cli/preview_server/` + `yacut-plugin/review-deck/ui/`
  - `open` 加载草稿成功时调用 `DraftHistoryStore::record_snapshot(..., "open")`；
  - Review Deck 参数更新写盘时调用 `record_snapshot(..., "update")`（带合并防抖）；
  - 新增 WS 命令 `history_list` / `history_undo` / `history_redo` / `history_restore`，审片台顶部展示 `Undo` / `Redo` 按钮与带 `note` 的版本下拉列表；
  - **顺带赋能 P1-3 A/B 对比**：对比视图可直接加载 `rXXXX.json` 作为 A 画面、当前 `draft.json` 作为 B 画面，零额外存储开发。

---

## 7. 待继续细化的开放问题（Open Questions）

下一轮细化可围绕以下 6 点逐一敲定：

1. **外部资产回退选型（§5）**：选 **方案 1**（仅告警）、**方案 2 + 3 组合**（轻资产 CAS 自动快照还原 + 大媒体不可变命名）、还是只对特定子集（如仅裸目录特效包 + 字幕）做 CAS？以及共享轻资产被还原时的安全策略。
2. **`update` 触发范围界定**：
   - `YACutEditor::update_params(...)` 当前只改内存中的 `DraftParams` 还是需要同步写回磁盘 `draft.json`？审片台拖滑块是「松手 commit 写盘 + 存快照」，还是「防抖 500–800 ms 自动写盘 + 存快照」？
3. **SHA-256 去重基准**：
   - 按**原始文件字节**算哈希（最快，零解析开销），还是按**规范化 JSON / `serialize_draft()`** 算哈希（忽略空格缩进差异）？
4. **快照上限与清理**：
   - `max_entries` 默认定 `50` 还是 `100`？是否提供 `yacut history clear <draft.json>`（含清理不再被任何快照引用的孤立 `blobs/`）？
5. **`open` 存快照的校验门槛**：
   - `preview open` 仅在 `parse_draft` 成功时存快照，还是必须 `validate` 0 error 才存？（建议：`parse_draft` 成功即存，允许有待修 error 时也能回退。）
6. **并发锁与审片台热刷**：
   - Review Deck 打开期间外部 CLI 执行 `yacut undo` 改写磁盘 `draft.json` 时，如何通知审片台热刷新（配合 P1-3 `--watch` 或经 `preview_server` 代理）？
