# Blender / Nuke 集成与 Clean-room 替代调研

> 状态：调研基线（2026-12）
> 关联文档：[外部算法插件](external_plugin_design.md) · [高阶视觉算法矩阵](advanced_vision_algorithm_matrix.md) · [特效资源包 `.yafx`](effect_package_design.md) · [色彩管理](color_management.md) · [渲染图架构](render_plan_architecture.md) · [fframes 与 Skia 矢量研究](fframes_and_skia_vector_research.md)

---

## 0. 结论摘要

1. **不建议把 Blender / Nuke 作为 YACut 核心的依赖**。它们的执行模型（3D DCC 场景求值、节点图全帧合成）与 YACut 的“按需渲染、任意 seek 立即出帧、确定性缓存”是结构性冲突，耦合成本高于实现等价能力的成本。
2. **唯一既干净又便宜的双向桥是 OFX（OpenFX，BSD-3-Clause 规范）**。以插件形式吃下外部生态，不碰 GPL、不碰专有代码，也不强制用户安装任何东西。
3. **Clean-room 只做 ROI 高的子集**：多层 EXR 读取 / roto+遮罩 / 节点合成图 / planar tracking / OIDN 降噪。**不要自研**：路径追踪渲染器、深度合成、去噪算法本体。

---

## 1. 先把“为什么想要”拆开

用户说“集成 Blender/Nuke”，实际诉求通常落在下面六件事之一，对应的能力归属完全不同：

| 真实需求 | 能力归属 | Blender | Nuke |
|---|---|---|---|
| A. 3D 标题 / 3D 动效 | 几何生成 + 光栅化 | 强 | 无 |
| B. 绿幕背景换成 3D 场景 / 虚拟制片 | 3D 渲染 + 合成 | 强 | 弱（合成强、渲染无） |
| C. 摄像机反求 + 屏幕/平面替换 | 摄影测量 + planar track | 强（libmv） | 强（CameraTracker） |
| D. 多层 EXR / AOV / 深度合成 | 图像 I/O + 合成语义 | 可输出 AOV | 本命 |
| E. 高级 roto / paint / 去穿帮 | 交互工具 + 修补算法 | 弱 | 本命 |
| F. 节点式合成构建（美术可编排流程） | 合成 DAG + 节点生态 | 有（Compositor） | 本命 |

**关键判断**：A/B/C 是“3D 能力缺口”，D/E/F 是“合成深度缺口”。这两类缺口的解法**不一样**，混在一起讨论会得出错误结论。第 3 节按集成模式讨论，第 4 节按能力逐个给 clean-room 替代。

---

## 2. 许可事实（先定边界，再谈方案）

| 组件 | 许可 | 对闭源商用的含义 |
|---|---|---|
| **Blender 应用本体** | GPL-2.0-or-later | 可**聚合分发**（作为独立可执行文件随安装包附带并履行 GPL 源码义务），**不可链接进闭源核心** |
| **Blender Python API（`bpy`）** | GPL（属 Blender 一部分） | 进程内嵌入即构成链接；随产品分发的 addon 必须 GPL 兼容 |
| **Cycles** | Apache-2.0（源码目录独立） | 可商用；`cycles_server` 独立进程/库用法是干净路径 |
| **EEVEE / Geometry Nodes** | GPL（Blender 一部分） | 只能走进程边界 |
| **libmv（摄像机反求）** | GPL | **红灯**，不可自链；需 clean-room 或替代库 |
| **Nuke（应用）** | 专有商业许可 | 不可分发、不可捆绑；每席位年费量级数千美元，批处理渲染同样占席位 |
| **Nuke NDK（C++ SDK）** | 专有，需单独授权 | 闭源插件可行但受合同约束，且绑定版本 |
| **OFX（OpenFX 规范/头文件）** | BSD-3-Clause | **绿灯**，可自由实现 host 与 plugin |

**法律结构只有两条线**：

```
[安全] 进程边界 + 文件交换（arm's length）
   YACut  --写输入-->  blender -b -P script.py  --写输出-->  YACut
   （只交换 glTF/USD/EXR/PNG，不共享地址空间，不分发对方代码）

[危险] 链接或嵌入
   YACut --link--> libblender / libnuke / bpy   -> GPL 传染 或 专有授权违约
```

**三个真实陷阱**：

1. 把 Blender 的 addon 或 Nuke 的 Python 脚本**随产品分发**——前者强制 GPL，后者要求用户机器上装 Nuke 才能跑。
2. 把 Cycles **静态链接**进闭源核心并顺手带入 Blender 场景图代码——Cycles 本身 Apache，但它依赖的 Blender 基础设施是 GPL。
3. 认为“Nuke 装在用户机器上就没事”——若默认工作流依赖 Nuke 渲染，等于把产品可用性建立在用户的商业许可之上。

---

## 3. 集成模式矩阵

工程量级按“需要新写的子系统数量”衡量，运行时成本沿用 [高阶视觉算法矩阵](advanced_vision_algorithm_matrix.md) 的 L 档口径。

| # | 模式 | 做法 | 许可风险 | 工程量级 | 运行时成本 | 可行性 | 结论 |
|---|---|---|---|---|---|---|---|
| **M1** | Blender 进程外批处理 | `blender -b scene.blend -P script.py -o out_####.exr`，YACut 只负责调用与取回 | 低（arm's length） | 中：3~4 个子系统（进程管理、资产往返、结果校验、超时/取消） | 进程启动数百 ms + 每帧秒级，**L5 以上** | 高 | **可行，作为可选后台渲染** |
| **M2** | Nuke 批处理 | 生成 `.nk` + `nuke -t script.nk` | 无（不分发） | 中：节点图序列化 + 参数映射 + 结果校验 | L5 以上，且依赖用户许可 | 中 | 只在“专业后期团队”场景成立 |
| **M3** | **OFX 双向** | ① YACut 实现 OFX host 加载第三方 `.ofx`；② YACut 内置效果导出为 OFX 供 Nuke 调用 | **无（BSD-3）** | 大：host 需实现属性系统、参数、ROI/瓦片渲染、多线程、图像格式协商 | L2~L4（取决于插件） | 高 | **最推荐的互操作路线** |
| **M4** | 资产交换（glTF / USD / OpenEXR） | 只统一“资产与图像”，不统一“执行” | 无 | 小~中：导入导出器 | 无额外运行时 | 高 | **应当先做**，是其余一切的前置 |
| **M5** | 内嵌 Cycles standalone | 链接 Apache-2.0 的 Cycles 作为内部渲染器 | 中（需严格隔离 GPL 依赖） | 很大：需自建场景图、材质、采样调度、降噪 | L5 以上 | 中低 | 只在“确定要做 3D 渲染”时才值得 |
| **M6** | 复用现有插件层 | 把外部 3D/合成当作 `video_processor` 插件，进程内或子进程 | 取决于实现方 | 小（架构已就绪） | 由插件决定 | 高 | **现有 [external_plugin_design.md](external_plugin_design.md) 已覆盖** |

**M3 的现实摩擦**：OFX 是为 CPU 图像 + 可选 GPU（OpenCL/CUDA/OpenGL）设计的，而 YACut 是 Vulkan/Metal 零回读管线。host 侧只能先支持 **CPU-only 图像效应插件**，GPU 效应插件需额外适配层。这决定了 OFX 只能定位为“互操作”而非“高性能内建”。

---

## 4. Clean-room 替代矩阵

按 ROI 排序。L 档指单帧运行时成本，工程量级指需要新写的子系统规模。

| 目标能力 | Blender/Nuke 提供 | 替代方案 | 许可 | 工程量级 | 运行时 | 可行性 | 建议 |
|---|---|---|---|---|---|---|---|
| **多层 EXR / AOV 读取** | 原生 | **OpenEXR**（BSD-3）+ 自研层选择与叠加 | 绿 | 小（I/O + 通道映射） | L1 | 高 | **优先做**，所有合成能力的地基 |
| **节点合成图（over/blur/glow/grade/matte）** | 原生 | 扩展现有 `.yafx` DAG + `CompositorOp` | 自有 绿 | 中（节点注册、端口类型、求值序） | L1~L2 | 高 | **优先做**，架构已具备雏形 |
| **降噪（渲染/视频）** | Nuke Denoise（专有） | **Intel Open Image Denoise（OIDN）** | 绿（Apache-2.0） | 小（调用 + 时域封装） | L2~L3 | 高 | **优先做**，性价比最高的一步 |
| **Roto 样条 + 羽化 + 运动模糊** | 原生 | Skia 路径（已集成）+ 自研关键帧/羽化/变形 | 绿 | 中 | L1~L2 | 高 | 可行 |
| **Paint / Clone / 去穿帮** | 原生 | 自研笔刷 + 帧间传播；图像修补可用 **LaMa**（Apache-2.0） | 绿 | 中 | L2~L4 | 中高 | 工程量在交互层而非算法 |
| **Planar Tracking** | Nuke CameraTracker | 自研：OpenCV 特征 + 单应估计 + 关键帧求解与平滑 | 绿（OpenCV Apache-2.0） | 中偏高 | L3 | 中 | 可行，精度调优周期长 |
| **摄像机反求（matchmove）** | Blender libmv（GPL） | **COLMAP**（BSD）+ **Ceres**（BSD-3）+ OpenCV 标定 | 绿 | 偏大 | L4（离线） | 中 | 只在强需求时做 |
| **3D 渲染** | Cycles / EEVEE | **MoonRay**（Apache-2.0）、**Mitsuba 3**（BSD-3）、**Filament**（Apache-2.0，实时） | 绿 | 大 | L5 / 实时档 | 中低 | **不自研渲染器**，需要就接开源 |
| **深度合成（Deep Compositing）** | Nuke 本命 | 自研 | — | 极大 | L4+ | 低 | **明确不建议**，市场窄、正确性成本极高 |
| **高端 Keyer（Primatte/Keylight 级）** | Nuke | 现有自研 chroma key 已覆盖多数场景；Primatte 需商业授权 | 绿 / 商业 | 小~中 | L1 | 高 | 现有实现继续迭代 |
| **高质量 Retime** | Nuke Kronos | **RIFE**（MIT）+ 自研光流回退 | 绿 | 中 | L3 | 中高 | 与插帧共用基础设施 |
| **3D 文字 / 2.5D 动效** | Blender 文本对象 | Skia 已有矢量文字 + 自研 3D 变换与透视 | 绿 | 小~中 | L1 | 高 | **最高 ROI 的“3D 感”能力** |

---

## 5. 代价分解（不按日历估，按结构估）

### 5.1 许可与采购成本

| 项 | 量级 |
|---|---|
| Blender | 0（GPL，可聚合分发） |
| Cycles / OIDN / OpenEXR / OFX / COLMAP / Ceres / MoonRay / Mitsuba / Filament | 0（均为宽松许可） |
| Nuke 席位 | 每席位年费量级数千美元；批处理/渲染同样占席位 |
| Nuke NDK | 需单独商业合同，且绑定版本 |
| Primatte 等专有 keyer | 需商业授权 |

### 5.2 工程规模（按子系统数）

| 项 | 需要新写的子系统 |
|---|---|
| M4 资产交换 | 2（EXR 读写、glTF/USD 导入导出） |
| M3 OFX host | 5+（属性系统、参数求值、ROI/瓦片、图像格式桥、插件生命周期） |
| M1 Blender 桥 | 4（进程管理、资产往返、结果校验、取消/超时） |
| 节点合成图 | 3（节点注册与端口类型、求值序与缓存、合并算子集） |
| Deep compositing | 6+（深度采样、层间排序、体积/不透明度积分、内存管理……） |

### 5.3 运行时成本

- **外部进程**：启动数百 ms，每帧渲染秒级 → 与 scrub/seek 交互完全不兼容，只能作为“后台烘焙”。
- **显存/内存竞争**：Blender 渲染会抢占 GPU，与预览冲突，需排队或限流。
- **确定性**：外部渲染器的浮点与多线程归约顺序不可控，会破坏 RenderPlan 缓存键语义。

### 5.4 维护成本

- Blender 版本漂移：`bpy` API 小版本破坏性变更频繁。
- Nuke 版本与许可形态：用户装什么版本不受控制，`.nk` 兼容性随版本变化。
- 跨平台分发：Blender 各平台包 300MB 量级；Nuke 完全不可分发。

---

## 6. 与 YACut 架构的现实冲突

| YACut 既有不变量 | Blender / Nuke 的模型 | 冲突后果 |
|---|---|---|
| 按需渲染，seek 到任意时间点立即出帧 | 场景求值 / 全帧合成，冷启动昂贵 | 拖动时间轴不可用 |
| 确定性缓存键（同输入必同输出） | 外部渲染器浮点与线程调度不保证 | 缓存失效或结果漂移 |
| 线性 `RGBA16F` 预乘 Alpha 工作空间 | Nuke 的 premult/straight 约定、Blender 各自色彩管理 | Alpha 边与色偏 |
| 核内唯一 OCIO 配置 | Nuke/Blender 各自带 OCIO config | 双配置漂移，成片色彩不一致 |
| 时间映射（变速/倒放/多轨） | 外部以“帧号”为单位 | 帧号语义错位 |
| `yacut` 单二进制分发 | 需 Python / Nuke 运行环境 | 分发形态被破坏 |

**一句话**：Blender/Nuke 是“离线、整段、以帧为单位、带完整环境”的工具；YACut 是“在线、按需、以毫秒时间戳为单位、单二进制”的引擎。二者可以**交换资产**，很难**共享执行**。

---

## 7. 建议路线（按 ROI 排序）

### 阶段 A：低成本、高收益、无许可风险

1. **OpenEXR 多层读取**（BSD-3）——所有专业合成素材的入口。
2. **节点合成图**——在现有 `.yafx` DAG 上补齐合并算子与端口类型。
3. **OIDN 降噪**（Apache-2.0）——同时覆盖渲染降噪与视频降噪需求。
4. **Roto + 遮罩增强**——复用 Skia 路径能力。

这四项都不引入外部进程，全部保持 L1~L2 与确定性。

### 阶段 B：专业性补齐

5. **Paint / Clone + 帧间传播**（交互层工作量大，算法可复用 LaMa）。
6. **Planar Tracking**（OpenCV 路线）。
7. **OFX host（CPU-only 起步）**——打开第三方插件生态，也为“从 Nuke 迁出”的用户提供入口。

### 阶段 C：3D 能力（需先验证商业价值）

8. **3D 文字 / 2.5D 动效**——用 Skia + 自研变换先满足大部分“3D 感”需求。
9. 若确有需求：**接开源渲染器**（MoonRay / Mitsuba 3 / Filament）或 **Blender 进程外桥（M1）**，作为可选后台渲染，不进入预览路径。
10. 摄像机反求（COLMAP + Ceres）——最后考虑。

### 明确的反模式（不要做）

- 不要链接 `libblender` / `bpy` / `libnuke`。
- 不要捆绑或依赖 Nuke；不要把 Blender addon 作为产品组件分发。
- 不要自研路径追踪渲染器、深度合成、去噪算法本体。
- 不要让核心工作流“必须安装 Blender”。

---

## 8. 待决策问题

1. **目标用户是否已有 Nuke/Blender 工作流？** 有 → OFX 桥价值高；没有 → 只有 clean-room 有意义。
2. **是“给 agent 用”还是“给人编排节点图”？** 给 agent 用 → 3D 渲染走后台批处理（M1）非常契合，因为 agent 本来就写脚本；给人用 → 交互式 roto/paint 优先级更高。
3. **商业形态**：本地单机 / SaaS / 插件市场？SaaS 会额外触发 AGPL 与商业渲染许可问题。
4. **是否需要“从 Nuke 迁出”的能力**：多层 EXR + 节点图 + roto 三件套是迁出用户的硬门槛。

---

## 9. 待核验项

1. OFX 规范（BSD-3）在 host 侧的 GPU 扩展（Metal/Vulkan）成熟度，以及主流第三方插件对纯 CPU 图像的依赖程度。
2. OIDN 在视频时域场景的实际效果与显存占用（官方定位是路径追踪降噪，视频需自行加时域约束）。
3. MoonRay / Mitsuba 3 / Filament 的许可与“可商用资产”边界（引擎宽松，但示例资产另有条款）。
4. Blender 聚合分发的 GPL 源码提供义务在安装包形态下的具体履行方式（需法务确认）。

