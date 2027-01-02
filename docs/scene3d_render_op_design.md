# Scene3D 渲染算子设计（RenderPlan 内的 3D 图层）

> 状态：设计草案（2026-12）
> 关联文档：[视频渲染图架构](render_plan_architecture.md) · [高阶视觉算法矩阵](advanced_vision_algorithm_matrix.md) · [Blender/Nuke 集成调研](blender_nuke_integration_research.md) · [特效资源包 `.yafx`](effect_package_design.md) · [色彩管理](color_management.md) · [外部算法插件](external_plugin_design.md)
> 核心源码：[render_plan.hpp](../src/yacut/core/runtime/render_plan.hpp) · [render_node_evaluator.cpp](../src/yacut/editor/render_node_evaluator.cpp) · [hal/renderer.hpp](../src/yacut/hal/renderer.hpp) · [ops/effect_op.cpp](../src/yacut/editor/ops/effect_op.cpp)

---

## 1. 目标与范围

**目标**：让 YACut 在 RenderPlan 体系内获得 3D 图层能力，覆盖两层能力：

- **第 3 层（真实感）**：PBR-lite 实时渲染，支持 glTF 资产、金属度/粗糙度材质、IBL 环境光、阴影、Bloom —— 面向"物件、科幻道具、硬表面"。
- **第 4 层（风格化）**：NPR 着色预设，量化光照、法线/深度描边、网点与颗粒 —— 面向赛璐璐、技术图解、漫画感。

两者**共享同一几何 / 相机 / 光照核心**，只在着色与后处理处分叉。

**不做**（明确边界）：

- 物理模拟（爆炸、流体、破碎）—— 属外部 DCC 领域。
- 电影级路径追踪 —— 以可选后端接入外部渲染器，不自研。
- 与实拍逐像素 Z 合并 —— 实拍无真实深度，见第 8 节。
- 角色面部特写级效果（次表面散射、毛发）。

**成功判据**：一个 3D 图层能在 RenderPlan 内作为 generator 参与求值，输出 beauty / depth / normal 三出口，缓存键可命中，预览期遵守 `raster_scale`。

---

## 2. 概念澄清：PBR 与 NPR 是同一条管线的两种着色

| 维度 | 真实感 PBR | 风格化 NPR |
|---|---|---|
| 目标 | 物理上正确 | 像某种绘画媒介 |
| 着色 | 金属度/粗糙度 BRDF、能量守恒 | 光照量化 2~3 阶、ramp 查表 |
| 高光 | 微表面模型 | 固定形状高光贴图 |
| 边缘 | 抗锯齿、景深抑制 | 法线/深度边缘检测描边 |
| 纹理 | PBR 贴图（normal/ORM） | 网点、笔触、纸张颗粒 |
| 后处理 | Bloom、DoF、ACES 色调映射 | 限色板、有序抖动、颗粒 |
| 典型产出 | 科幻道具、产品展示 | 赛璐璐动画、技术图解、漫画 |

**结论**：两者共享几何、相机、阴影、IBL 与最终合成，分叉点只有着色函数与后处理链。因此实现为**一个渲染核心 + 两套着色预设**，而不是两个渲染器：

```
IScene3DRenderer::render(SceneRenderRequest{
    shading_preset: pbr | stylized,
    quality:        preview | export,
    ...
})
  ├─ pbr      : metallic-roughness + IBL + shadow + Bloom/DoF/ACES
  └─ stylized : quantized lighting + outline + halftone/grain
```

---

## 3. 在 RenderPlan 中的位置

### 3.1 体系要素映射

| 体系要素 | 现状 | 3D 的用法 |
|---|---|---|
| `RenderOp` 闭合 `std::variant`（当前 8 个算子） | [render_plan.hpp](../src/yacut/core/runtime/render_plan.hpp) | 新增第 9 个 `Scene3DOp` |
| 多出口 `output_count` + `PortRef{node, port}` + 任意扇出 | 已有 | beauty / depth / normal 三出口 |
| `std::visit(OpDispatcher{...})` 单点分发 | [render_node_evaluator.cpp:136](../src/yacut/editor/render_node_evaluator.cpp#L136) | 新增一个 dispatch 分支 |
| HAL 能力接口按"渲染能力"切分 | [renderer.hpp:606](../src/yacut/hal/renderer.hpp#L606) `IClaheRenderer` | 新增 `IScene3DRenderer`，与 CLAHE 同构 |
| `evaluated_args` + Lua 5.4 参数求值 + L1 关键帧 | 已有 | 相机位姿、光源、材质参数 |
| `raster_scale` 预览降分辨率 | 已有 | 3D 必须遵守 |
| 线性 `RGBA16F` 预乘工作空间 | 已有 | 直接输出，跳过 `ColorNormalizeOp` |

### 3.2 图拓扑

```
[Scene3DOp]  output_count = 3
   ├─ port 0 beauty  --+
   ├─ port 1 depth   --+--> [EffectOp: NPR 风格化（现有全屏 shader）]
   └─ port 2 normal  --+          |
                                  v
                          [CompositorOp] <-- [ClipDecodeOp -> ColorNormalizeOp]
                                  |
                                  v
                            最终帧 RGBA16F
```

### 3.3 端口契约

| 端口 | 名称 | 格式 | 用途 |
|---|---|---|---|
| 0 | beauty | `RGBA16F` 预乘 Alpha，线性 | 直接进合成 |
| 1 | depth | `RGBA16F`，R 通道存归一化深度 | Z 遮挡、景深、深度描边 |
| 2 | normal | `RGBA16F`，XYZ 映射到 [-1,1] | NPR 描边（法线边缘比深度边缘干净） |

### 3.4 为什么是独立算子而非扩展 GeneratorOp

`GeneratorOp` 承载的是向量/文字生成（`vector_style`、`sizing_mode`、无持久 GPU 资源）。3D 需要**持久的几何/材质/纹理 GPU 资源**与独立的生命周期管理。两者放进同一算子会导致资源模型互相污染。推荐做法：**`.yafx` 的 generator 包 manifest 声明 `renderer: "scene3d"` 来产出 `Scene3DOp`**，资产模型不变、IR 保持类型化。

---

## 4. 不变量：RenderPlan 必须保持纯数据

[render_plan_architecture.md](render_plan_architecture.md) 明确要求 `RenderPlan` 是"不持有解码器、文件句柄或显存等重资源，可拷贝、可打印"的纯值类型。因此：

```
[错误] 把 mesh / VBO / 材质贴图 / 渲染器句柄塞进 Scene3DOp
       -> RenderPlan 不再可拷贝，缓存键失效，跨线程共享崩溃

[正确] Scene3DOp 只带纯值字段
       -> 求值时从 Scene3DCache 取 GPU 资源句柄
```

### 4.1 `Scene3DOp` 字段（纯值）

```
scene_asset_id      场景包资产 ID
scene_revision      资源版本（资产变更时递增）
camera              CameraPose{pos, quat, focal, sensor, near, far, shutter}
shading_preset      pbr | stylized
quality             preview | export
evaluated_args      经 Lua/关键帧求值的参数集（光源、材质覆写）
canvas_width/height 输出尺寸
raster_scale        预览降采样系数
output_count        3
```

### 4.2 `Scene3DCache`

参照 `ClipSessionManager`（5 态会话池）与 `ImageLoadOp` 的有界 LRU：

| 属性 | 设计 |
|---|---|
| 键 | `scene_asset_id` + `scene_revision` |
| 内容 | 网格 VBO/IBO、材质描述、纹理句柄、IBL 预过滤贴图 |
| 容量 | 有界 LRU，桌面与移动端分别设上限 |
| 失效 | 跟随 `epoch` 与 `EpochBarrier`；资产修订号变化即失效 |
| 生命周期 | 不跨帧隐式保留状态；无引用即释放 |

---

## 5. HAL 能力接口

新增 `IScene3DRenderer`，与 `IClaheRenderer` / `ICompositorRenderer` 同族：

```
class IScene3DRenderer {
 public:
  virtual Task<Expected<RenderResult>> render(const SceneRenderRequest& request,
                                              const VideoToken& token) = 0;
};
```

`SceneRenderRequest` 关键字段：`input`（可选背景，用于 3D 叠加在实拍上）、`scene`（已解析的场景描述）、`camera`、`preset`、`quality`、`canvas`、`raster_scale`、`output_ports`。

### 5.1 三端实现矩阵

| 平台 | 实现 | 说明 |
|---|---|---|
| Vulkan | 原生光栅管线 + 阴影 pass + IBL 采样 | Windows / Linux / Android |
| Metal | 原生光栅管线 | macOS / iOS |
| CPU | **不实现光栅器**（见第 13 节决策 B）；无 GPU 时返回透明帧 | 避免一个高成本、低收益的等价实现 |

一致性测试通过软件 Vulkan（lavapipe）在 CI 上跑固定场景 + 逐像素比对，保证 Vulkan 与 Metal 的算法语义一致（采样数、量化阈值、描边核固定）。

---

## 6. 相机与关键帧

相机是**每帧定值**，与 `evaluated_args` 完全同构，不是状态：

```
Lua/关键帧求值(L1)  -->  CameraPose{ pos, quat, focal, sensor, near, far, shutter }
                              |
                              v
                     Scene3DOp.camera（纯值字段）
```

收益：运镜天生可缓存、可 seek、可倒放，不会出现外部 DCC 那种"逐帧有状态"导致的非确定性。景深与运动模糊参数同样从这里出，不依赖时间累积。

必要字段：焦距、传感器尺寸、近远裁、快门角。景深需要光圈与对焦距离；运动模糊需要快门角与相机速度，而不是多帧累积。

---

## 7. 确定性与缓存

### 7.1 缓存键

```
key = hash(scene_asset_id, scene_revision, camera_pose, shading_preset,
           evaluated_args, canvas_w/h, raster_scale, output_count)
```

### 7.2 必须禁用

- TAA / 抖动采样（引入帧序依赖，破坏缓存键语义）
- 时间累积（同上前提，且与 seek 冲突）
- 随机采样 / 蒙特卡洛（除非固定种子且采样数固定）
- 依赖帧序的 LOD 或渐进式细化

### 7.3 TAA 与确定性的取舍

| 选择 | 画质 | 确定性 | 结论 |
|---|---|---|---|
| TAA + 抖动采样 | 高（边缘干净，可做时域降噪） | **破坏** | 不得进入核心路径 |
| MSAA / SMAA（空间域） | 中（边缘略糙，高光易闪） | 保持 | **核心路径的选择** |
| 离线高采样 + 固定种子 | 最高 | 保持 | 导出 / 离线路径 |

即：用少量边缘画质换取确定性，是可接受的买入成本。若将来确需 TAA，只能作为"预览模式"开关，不参与缓存键。

---

## 8. 与实拍合成的边界

| 路径 | 可行性 | 说明 |
|---|---|---|
| Alpha 合成 + 图层顺序 | 高，近零成本 | 现有 `CompositorOp` + `layer` 排序 `(layer, track, clip_id)` |
| 3D 场景内 Z 测试 + 深度合并 | 高 | 场景自遮挡；`MaskApplyOp` 增加 depth mode |
| 与实拍逐像素 Z 合并 | **不做** | 实拍无真实深度；需单目深度估计（L4，插件层），且边缘易出光晕 |

务实边界：**3D 元素之间做真 Z，与实拍之间用 matte 与图层顺序**。

---

## 9. 资产与材质

| 项 | 选择 | 许可 |
|---|---|---|
| 资产格式 | glTF 2.0 / GLB（metallic-roughness） | 规范开放 |
| 加载器 | `cgltf` 或 `tinygltf` | MIT |
| 材质通道 | baseColor / normal / ORM(occlusion-roughness-metallic) / emissive | — |
| 环境贴图 | HDRI（`.hdr` / `.exr`） | **OpenEXR BSD-3** |

**注意**：做真实感 3D 会第三次撞上 [media_support_audit.md](media_support_audit.md#L187) 中"OpenEXR 不做"的决策——HDRI 环境贴图基本以 EXR/HDR 分发。这是该决策应当被反转的第三条证据（前两条：VFX 素材、多层合成）。

色彩处理：贴图按 sRGB 解码到线性后参与光照；输出直接落在 `RGBA16F` 线性空间，不经过 `ColorNormalizeOp`。

### 9.1 为什么是 EXR 而不只是 HDR

OpenEXR（ILM 开发，ASWF 托管，**BSD-3**）是影视中间帧与交换格式，与"给人看的图片"有本质区别：

| 特性 | 说明 | 对 3D 的意义 |
|---|---|---|
| 浮点（half / float） | 可保存 > 1.0 的亮度 | 高光与发光体不被截断，保留重曝光 / Bloom 余地 |
| 任意命名通道 | 不限于 RGB，可含 `Z` / `normal.XYZ` / `albedo` / `Cryptomatte` | AOV 分层合成 |
| 多 part / 多层 | 一个文件打包 beauty + 深度 + 全部 AOV | 一次读取，避免重复解码 |
| 布局 | scanline 与 tiled 两种 | tiled 利于局部读取与并行 |
| 色彩元数据 | `chromaticities` 决定文件色域 | 配合 OCIO 才不偏色 |
| 压缩 | ZIP / PIZ / DWA-A/B / HTJ2K | 压缩率与解码速度差异大 |
| deep | 每像素多采样 + 深度 | 体积与几何交错的深度合成（本期不做） |

**代价**：1080p half RGBA 单帧约数 MB，多层 AOV 达几十 MB；4K 多层 30fps 吞吐可达每秒数 GB，瓶颈在磁盘与解压而非 GPU。因此 EXR 只用于交换与导出，不用于预览（预览走代理）。

### 9.2 支持分档（决定 S 阶段范围）

四档成本差一个数量级，不应笼统表述为"支持 / 不支持 EXR"：

| 档 | 内容 | 工程量级 | 覆盖场景 | 本期 |
|---|---|---|---|---|
| **A** | scanline + half + RGBA 单部读写 | 小 | HDRI 环境贴图、单层渲染输出 | **做** |
| **B** | 多 part / 多层 + 通道选择 | 中 | VFX 素材接入、AOV 分层合成 | 按需 |
| **C** | tiled + float + 色彩元数据映射 OCIO | 小~中 | 大分辨率、正确色域解释 | **做** |
| **D** | deep | 大 | 体积与几何交错的深度合成 | **不做** |

D 档不做的理由与 [Blender/Nuke 集成调研](blender_nuke_integration_research.md) 一致：deep 是节点合成的护城河，正确性成本极高而适用面窄；需要时由外部合成环节完成。

### 9.3 最小子集与一致性要求

- **依赖**：`OpenEXR` + `Imath`（均 BSD-3），与 skia / ffmpeg 并列进 `third_party/`，无许可问题。
- **读取路径**：half 通道直接映射到 `RGBA16F`，零精度损失；float 通道在读取时降采样或保留（按用途决定）。
- **色彩**：`header.chromaticities` → OCIO 源空间；缺失时回落项目默认工作空间（按 [color_management.md](color_management.md)）。
- **写入**：导出后期素材时输出 half RGBA，可选附 `Z`。
- **与 FFmpeg 的关系**：FFmpeg 的 EXR 解码仅覆盖单部图像，无法替代 OpenEXR 库的多 part / 多层能力（具体覆盖范围待核验）。
- **CI**：固定样本集（half / float / tiled / 多 part）+ 逐像素比对，防止压缩算法与通道映射回归。

**该决策需要反转**：[media_support_audit.md](media_support_audit.md#L187) 现标注为"不必支持 / P3"，理由是"属影视 VFX 与修图软件范畴"。在 3D 真实感与 VFX 接入的前提下，该判断已不成立——这是同一决策第三次成为阻碍（前两次：VFX 素材、多层合成）。

---

## 10. 风格化（NPR）的落点

NPR 大部分**不需要新算子**：

| 效果 | 落点 |
|---|---|
| 光照量化、ramp 查表、风格化高光 | `IScene3DRenderer` 的 `stylized` 预设内部 |
| 法线/深度描边 | `EffectOp` + 现有 `ICustomShaderRenderer`（消费 port 1/2） |
| 网点、笔触、纸张颗粒、限色板 | `EffectOp` 全屏多 Pass shader |
| 与实拍同调色 | 现有 `builtin: "color_grade"` |

这也是多出口输出 normal 的原因：**描边的质量取决于法线边缘，而不是深度边缘**。

---

## 11. 改动散点清单

`RenderOp` 是闭合 variant，新增算子会牵动多处，工程量主要在这里而非渲染器本身：

| 位置 | 改动 |
|---|---|
| `render_plan.hpp` | `Scene3DOp` 结构体 + variant 成员 |
| `render_plan.cpp` / `validate_render_plan()` | 端口数、拓扑序、参数校验 |
| `render_node_evaluator.cpp` | `OpDispatcher` 新增分支 |
| `CachedRenderPlanBuilder` / 缓存键 | 草稿 → op 的构建与键组成 |
| `hal/renderer.hpp` | `IScene3DRenderer` + `IRenderer::scene3d_renderer()` |
| `platform/vulkan` / `platform/apple` | 两套光栅管线实现 |
| `draft_validator_*` | 新 schema 校验（`renderer: "scene3d"`、preset 枚举） |
| `tests/` | 确定性、端口、边界、缓存命中 |

---

## 12. 落地顺序

| 步 | 内容 | 是否新增算子 |
|---|---|---|
| **S1** | 单 quad + unlit/lambert + 相机透视 + beauty 出口 | 是（最小 `Scene3DOp`） |
| **S2** | glTF 加载 + PBR-lite 材质 + 方向光 + 阴影贴图 | 否 |
| **S3** | HDRI / IBL + Bloom（科幻发光）；依赖 EXR A + C 档（§9.2） | 否 |
| **S4** | depth + normal 出口；场景内 Z 测试；与实拍合成 | 否 |
| **S5** | NPR 预设（量化光照 + 描边 + 网点） | 否 |
| **S6** | 相机关键帧 + DoF + 运动模糊 | 否 |
| **S7**（可选） | 离线路径追踪后端（同场景描述，换渲染器） | 否 |

S5 排在 S4 之后是有意的：先把真实感跑通，风格化只是换一套着色预设；顺序反过来会因缺少 IBL/Bloom 而误判真实感不可行。

**双后端收益**：若场景描述为纯数据（相机、材质、光照、几何引用），同一份场景既可由实时 PBR-lite 渲染，也可交给离线路径追踪器出电影级画面，无需重建场景。

---

## 13. 待定决策

| # | 决策 | 建议 | 影响 |
|---|---|---|---|
| A | 3D 走独立 `Scene3DOp` 还是塞进 `GeneratorOp` | **独立算子**，由 generator 包 manifest 的 `renderer: "scene3d"` 产出 | 资源模型是否被污染 |
| B | 是否实现 CPU 光栅器兜底 | **不实现**，无 GPU 返回透明；CI 用 lavapipe 跑一致性 | 偏离"三端一致"惯例，需确认 |
| C | 场景描述放草稿还是放 `.yafx` 包 | **放包内**（脚本 + 场景 JSON），草稿仅引用 `type: "graphic"` clip | agent 写包而非巨型草稿字段 |
| D | OpenEXR 支持范围 | **A + C 档先做**（scanline half RGBA + tiled/float/色彩元数据），B 按需，**deep 不做** | 决定 S3 能否开工 |

---

## 14. 风险与反模式

| 风险 | 说明 | 缓解 |
|---|---|---|
| 显存生命周期 | 场景资源常驻导致显存膨胀 | `Scene3DCache` 有界 LRU + epoch 失效 |
| 双后端 shader 漂移 | Vulkan/Metal 语义不一致 | 固定算法参数 + lavapipe 逐像素比对 |
| `raster_scale` 被忽略 | 性能模型破裂 | op 层强制传入，渲染目标按缩放分配 |
| 变体散点成本 | 每个新 op 都要改 8 处 | 先跑通最窄链路，逐个维度扩展 |

**反模式（不要做）**：

- 不要把 mesh/VBO/纹理句柄放进 `Scene3DOp`。
- 不要引入 TAA 或任何帧序依赖。
- 不要自研路径追踪渲染器；需要电影级就接外部后端。
- 不要为 3D 新增轨道类型或资产类型；复用 generator 包模型。
- 不要在无 GPU 环境写 CPU 光栅器（决策 B）。
