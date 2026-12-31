# YACut 高级色彩能力设计

> 状态：Phase 1–2 与确定性 `builtin: "clahe"` 已落地（`builtin/chroma_key.yafx`、`builtin/levels.yafx`、单 Pass `builtin: "color_grade"`、零回读 Compute+Frag/CPU `builtin: "clahe"`、`yacut color analyze`、`yacut color match`）；剩余 Phase 3（RGB 曲线、外部插件时序动态去雾与审片台 Scopes）规划中  
> 关联文档：[色彩管理](color_management.md) · [外部算法插件](external_plugin_design.md) · [特效资源包 `.yafx`](effect_package_design.md) · [算法与平台许可矩阵](platform_av_algorithm_matrix.md)

---

## 1. 目标与能力边界

在现有线性工作空间（`RGBA16F` + `BT.709` / `Display P3` / `BT.2020 HDR` / `ACES 2.0 OCIO`）基础上，规划面向专业剪辑与 AI 自动化成片的高级色彩与抠像前处理能力：

1. **高阶直方图调色（Histogram-based Color Grading）**
   - **色阶与色调曲线（Levels & Tone Curves）**：黑场、白场、中间调 Gamma、输出限幅、RGB/Luma 分通道曲线。
   - **镜头间色彩匹配（Shot Match / Color Match）**：将目标镜头亮度与色彩分布对齐至参考帧/参考图（直方图匹配、Reinhard 统计迁移、3D 颜色最优传输 / LUT 拟合）。
   - **自动曝光与自动白平衡（Auto Exposure / Auto Balance）**：基于分位数裁剪（如 0.5% / 99.5%）自动纠偏过暗、发灰或色温偏移。
   - **局部对比度增强（CLAHE / 去雾）**：面向逆光、航拍去雾与水下/暗光增强。
2. **色度抠像（Chroma Key）与色彩衔接**
   - 绿幕/蓝幕色度键控（色度距离 + 容差/柔化 + 溢色抑制 Despill + 边缘腐蚀/羽化 + 垃圾遮罩 Garbage Matte），输出线性预乘 Alpha 进入合成管线。

---

## 2. 色彩空间约束（核心红线）

> [!IMPORTANT]
> **严禁在 `RGBA16F` 线性光工作空间直接做均匀直方图分箱。**
> 线性光下绝大多数暗部与中间调像素挤在 `[0.0, 0.18]` 区间，均匀分箱会导致暗部色阶严重塌陷、高光统计失真，且无法正确处理 HDR `> 1.0` 像素。

所有直方图统计、分布匹配与局部均衡均遵循统一空间转换契约：

```mermaid
flowchart LR
    A["Working Space\n(Linear RGBA16F)"] --> B["Perceptual / Log Shaper\n(Log2 / ACEScct / sRGB / Oklab)"]
    B --> C["Histogram / CDF / Optimal Transport\n(统计与映射拟合)"]
    C --> D["1D Curve / 3D LUT (.cube)\n或 Shader 映射"]
    D --> E["Inverse Shaper → Linear RGBA16F"]
```

- **亮度/色阶/自动曝光**：优先在 **Log 空间（如 ACEScct / Log2）** 或 **sRGB 传递空间**分箱，天然兼容 SDR 与 HDR 高光滚降。
- **跨镜头色彩匹配（Shot Match）**：优先在 **Oklab** 或 **CIE Lab** 感知均匀空间解耦亮度（$L$）与色度（$a, b$），避免调整对比度时产生色相偏移。
- **Chroma Key（色度抠像）**：键控采样在 **IDT 之后、风格化 Look LUT 之前** 的统一色彩空间执行；键控内部在 YCbCr / 归一化色度平面计算色度距离与 Despill，最终以线性预乘 Alpha 输出给下游调色与合成。

---

## 3. 静态 vs 动态视频直方图调色（防闪烁方案）

视频不能朴素地“逐帧独立做直方图均衡/匹配”，否则前景物体进出画面或镜头扫过光源时会引发剧烈的**亮度呼吸/闪烁（Luminance Pumping / Flickering）**。

YACut 按使用场景分三种策略落地：

| 模式 | 机制 | 随机 Seek 确定性 | 典型场景 |
|---|---|---|---|
| **① 片段级静态匹配（Per-Clip Static）** | 对镜头采样代表帧（或多帧中位数直方图），一次性拟合 1D 曲线或 3D `.cube` LUT | **完全确定** | 多机位统一影调、参考图一键仿色（主流 NLE 默认模式） |
| **② 关键帧采样 + 参数/LUT 插值** | 在光线变化关键时间点（如进出室内外）采样并生成多个 LUT/色阶关键帧，中间帧在参数空间或双 LUT 混合插值 | **完全确定** | 镜头内光线渐变、可控动态调色 |
| **③ 两遍离线分析（2-Pass → 1-Pass）** | Pass 1 扫描整段视频提取逐帧直方图包络，剔除闪光灯等离群帧、在 **Scene Cut（切镜点）** 处断开并做时间域低通平滑；Pass 2 按时间戳 $O(1)$ 查表应用 | **完全确定** | 全自动动态曝光/白平衡、无人值守 AI 批处理成片 |
| **④ 实时时间域平滑（Temporal EMA）** | 逐帧对 CDF / 黑白点分位数做指数移动平均（$\tau \approx 0.5\text{s} \sim 2.0\text{s}$），检测切镜点立即重置状态 | 近似（需预热窗口） | 实时去雾、动态 CLAHE、流式预览 |

---

## 4. 在 YACut 架构中的落点

遵循「**轻量确定性能力内建 / 重型与自适应算法走分析或插件**」的分层原则：

1. **内建 GPU Op / `.yafx` 滤镜（零额外进程开销）**
   - **Levels（色阶）**、**RGB/Luma 曲线**、**Chroma Key（色度抠像 + Despill）**：直接作为跨 Vulkan / Metal / CPU 的着色器节点接入 `RenderPlan`（`EffectOp`），支持 L1 关键帧动画与实时预览。
   - **直方图监视器统计（Scopes）**：预览端可选降采样计算 256-bin Luma/RGB 直方图，供审片台 UI 展示。
2. **离线分析 CLI（2-Pass / Shot Match → 写回草稿）**
   - 新增分析子命令（如 `yacut color match` / `yacut color analyze`）：输入源片段与参考帧，在感知空间完成直方图/颜色分布匹配或 2-Pass 包络平滑，输出标准 `.cube` 3D LUT 文件或草稿 L1 关键帧参数。
   - **优势**：渲染与导出期零额外推理/统计开销，100% 复用现有 OCIO / 3D LUT 管线与确定性缓存。
3. **外部算法插件通路（`video_processor`）**
   - 实时动态 CLAHE、复杂去雾、AI 智能调色等高算力或带时序状态的算法，经 [外部算法插件设计](external_plugin_design.md) 的 `IVideoProcessorPlugin`（`stateful_temporal = true`）接入 `RenderPlan`，统一受 `CancelView` 与 `SerialExecutor` 调度。

---

## 5. 实施进度与分期计划

- **✅ Phase 1（已落地）**：
  - 随包基础工程滤镜 `assets/effects/builtin/chroma_key.yafx`（2-Pass YCbCr 键控 + Despill + 边缘腐蚀/羽化）与 `assets/effects/builtin/levels.yafx`（线性 WB + ACEScct Log 色阶）；
  - 统一单 Pass 内建节点 `builtin: "color_grade"`（支持片段/轨道/调节层 `effects[]` 自由排序，可选线性 WB + ACEScct Log Levels + 预烘焙 `.cube` Look 3D LUT，覆盖 Metal / Vulkan / CPU 三端与恒等 0-Pass 短路，所有数值参数支持 L1 关键帧）；
  - 确定性局部对比度增强 / 去雾内建节点 `builtin: "clahe"`（Metal / Vulkan 单命令缓冲 2x Compute + 1x Fragment 零回读管线 + CPU 等价参考实现；ACEScct Log 128-bin 分块直方图 + `global_blend` 全局混合防呼吸效应 + `clip_limit` 截断重分配 + 双线性 CDF 保色相亮度增益；`strength <= 0` 零开销短接，全部参数支持 L1 关键帧）。
- **✅ Phase 2（已落地）**：
  - `yacut color analyze`（Log/ACEScct 分位数自动曝光/白平衡、2-Pass 切镜防闪烁 `--keyframes`、绿/蓝幕自动吸色 `--chroma-key`）；
  - `yacut color match`（正则化 1D L-CDF 亮度曲线 + Shadows/Midtones/Highlights 3-Zone Oklab 亮度分段色度迁移，导出标准 `.cube` 3D Look LUT）；
  - 配套按需加载 Skill 文档（`YACut-plugin/skills/yacut-editor/references/color-grading.md`）。
- **⏳ Phase 3（后续按需规划）**：RGB 分通道曲线、经外部插件通路接入带时序状态的高级动态去雾，以及 Review Deck 实时直方图 Scopes 面板。
