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

### 10.1 风格化的四个杠杆

风格名目繁多，但拆开只有四个可调杠杆，组合即穷举绝大多数风格：

```
(1) 光照处理   量化 / 移除 / 替换明暗逻辑
(2) 边缘处理   描边类型、线宽调制、断线、飞白
(3) 媒介纹理   纸纤维、布纹、油墨网点、颗粒、扫描线
(4) 色彩       限色板、分色、伪彩映射、双色调
```

判断一个风格落在哪个算子，只需看它动了哪几个杠杆：**只动 (3)(4) 的纯后处理即可（`EffectOp`）；动 (1)(2) 的通常需要 3D 几何配合；需要真实媒介物理的（渗化、褶皱）则依赖资产或模拟。**

### 10.2 风格谱系

**动画与漫画系**

| 风格 | 视觉钥匙 | 关键技术 | 落点与成本 |
|---|---|---|---|
| 赛璐璐 / 日式动画 | 2~3 阶光照、干净描边 | 光照量化 + ramp + 后处理描边 | 渲染器内 + `EffectOp`，L1~L2 |
| 美式漫画 | 粗黑边、网点、硬阴影 | 描边加粗 + halftone + 硬阶 | `EffectOp`，L1~L2 |
| 低多边形 | 面片硬边、无平滑法线 | 关闭法线平滑 + flat shading | 渲染器内，L1 |
| 2.5D 手绘贴片 | 手绘平面 + 视差 | 现有 Skia 分层 + 变换 | 现有能力，L1 |
| Q 版 / 黏土玩具 | 圆润造型、高频材质 | 几何与材质，非着色问题 | 资产 |

**绘画媒介系**

| 风格 | 视觉钥匙 | 关键技术 | 落点与成本 |
|---|---|---|---|
| 水彩 | 边缘暗化、色块渗化、纸纹 | 边缘暗化 + 纸纹 + 湿边；真渗化需扩散 | `EffectOp`，L2（近似）/ 模拟 |
| 油画 / 厚涂 | 笔触高度、堆叠感 | 笔触纹理 + 高度场转法线做假光照 | `EffectOp` + 纹理，L2 |
| 素描 / 铅笔 | 交叉排线、纸纹、手抖线 | 亮度转 hatching + 纸纹 + 确定性抖动 | `EffectOp`，L2 |
| 水墨 | 五墨阶、飞白、洇开 | 见 10.4 分档 | L2 ~ L5 |
| 工笔 | 均匀细线 + 分层罩染 | 3D 出轮廓 → Skia 矢量线 + 分层平涂 | 渲染器 + Skia，L2 |
| 版画 / 木刻 | 硬边分层、刻痕留白 | 亮度分层 + 噪声切割 + 边缘粗化 | `EffectOp`，L2 |
| 铜版画 / 蚀刻 | 密集交叉线 | hatching 密度随亮度 | `EffectOp`，L2~L3 |
| 浮世绘 | 平涂 + 木刻线 + 限色 | 平涂分层 + 黑线 + 纸纹 + 色板 | `EffectOp`，L2 |
| 点彩派 | 纯色点阵列 | 点采样 + 颜色平均 + 固定网格 | `EffectOp`，L2 |

**平面与印刷系**

| 风格 | 视觉钥匙 | 关键技术 | 落点与成本 |
|---|---|---|---|
| 半调网点 | 大小变化的点 | 屏幕空间网点阈值 + CMYK 分色 | `EffectOp`，L1 |
| Risograph | 油墨错位、颗粒、限色 | 分色 + 通道位移 + 颗粒 | `EffectOp`，L1 |
| 丝网印刷 | 平涂 + 套印错位 | 限色 + 位移 + 边缘破损 | `EffectOp`，L1 |
| 像素画 | 硬像素网格、限色 | 降采样 + 有序抖动 + 色板量化 | `EffectOp`，L1 |
| 蓝图 / 工程图 | 蓝底白线、网格 | 线框 + 单色 + 网格 | `EffectOp`，L1 |
| 剪纸 / 拼贴 | 硬轮廓、纸边阴影 | 分层 + 投影 + 边缘粗糙化 | `EffectOp`，L2 |

**材质拟真系**

| 风格 | 视觉钥匙 | 关键技术 | 落点与成本 |
|---|---|---|---|
| 黏土定格 | 手捏造型、停格微抖 | 材质 + 逐帧微位移（须确定性抖动） | 资产 + L2 |
| 纸模 / 折纸 | 折痕硬边、纸纹 | 折痕法线 + 硬边 + 纸纹 | 资产 + L2 |
| 织物 / 毛线 | 纤维体积感 | 材质 + 各向异性 + 高频法线 | 资产 |
| 塑料 / 搪胶 | 高光圆润、次表面感 | PBR + 强 specular + 轻微 SSS | 渲染器内，L2 |

**科技与光学系**

| 风格 | 视觉钥匙 | 关键技术 | 落点与成本 |
|---|---|---|---|
| 线框 / 结构图 | 只剩边 | 几何线框 pass 或后处理边缘 | 渲染器 `EffectOp`，L1 |
| 全息投影 | 扫描线、边缘发光、加法混合 | 扫描线 + 菲涅尔边缘 + 色散 | `EffectOp`，L2 |
| 点云 | 粒子化表面 | 点采样 + 深度排序 | 渲染器内，L3 |
| 体素 | 方块化 | 体素化 + 面剔除 | 渲染器内，L3 |
| 热成像 / 夜视 / X 光 | 伪彩映射 | 亮度 → LUT 伪彩 + 噪声 | `EffectOp`，L1 |
| 故障 / 数据错乱 | 块位移、通道错位 | 分块位移 + RGB 分离 + 扫描噪声 | `EffectOp`，L1 |
| CRT / VHS | 扫描线、色渗、桶形畸变 | 全屏后处理 | `EffectOp`，L1 |
| 胶片模拟 | 颗粒、光晕、门闪 | 颗粒 + halation + 色彩矩阵 | `EffectOp`，L1 |

### 10.3 二次元的六层结构

二次元（卡通渲染）不是单个 shader，而是叠出来的图层，顺序如下（自下而上）：

| 层 | 内容 | 实现 | 常见问题 |
|---|---|---|---|
| 01 | 基础色 · 手绘贴图 | 固有色甚至阴影直接画进贴图 | 光照一动即崩 |
| 02 | 光照量化 | `N·L` 分档或 ramp 查表；高光用固定形状贴图 | 台阶边界锯齿、色带 |
| 03 | 阴影形状控制 | 固定阴影图 / SDF 脸阴影 / **法线编辑** | 用物理阴影会脏 |
| 04 | 描边 | 法线+深度不连续检测，或背面膨胀 | 线宽未按屏幕空间归一 |
| 05 | 轮廓光 | `1−N·V` 阈值化叠色 | 与描边互相糊边 |
| 06 | 后期分级 | 限色板、有序抖动、色差、颗粒 | 抖动图案运动时爬行 |

**可行性分档**：

| 档 | 内容 | 依赖 | 建议 |
|---|---|---|---|
| **T-A 道具/机械** | 量化光照 + 后处理描边 + 限色板 | 仅渲染器（PBR-lite 加预设） | **做**（S5） |
| **T-B 场景/建筑** | T-A + ramp 贴图 + 固定阴影图 | 美术贴图与资产约定 | 视需求 |
| **T-C 角色特写** | 法线编辑、SDF 脸阴影、头发/眼睛子系统 | **DCC 侧资产制作 + 专用着色分支** | **不自研**，交外部资产管线或 2D 层 |

### 10.4 水墨与工笔

两者的技术骨架完全不同：**工笔是"线 + 分层平涂"，接近矢量插画；水墨是"墨在纸上的动力学"，本质是扩散模拟。**

| 档 | 内容 | 实现 | 成本 | 确定性 | 建议 |
|---|---|---|---|---|---|
| **G-1 工笔线描** | 曲率线宽 + 分层平涂 | 3D 出轮廓/分层 → Skia 矢量渲染 | 中 | 保持 | **做**（与现有 Skia 能力最契合） |
| **K-A 水墨后处理** | 边缘笔触化 + 纸纹 + 墨阶 | `EffectOp` 全屏 shader | 小 | 保持 | **做**（"意象"级） |
| **K-B 笔触生成** | 曲率场笔触种子 + 笔刷图集 | 渲染器内 + `EffectOp` | 中偏高 | 保持（逐帧独立） | 视需求 |
| **K-C 扩散模拟** | 纸纤维吸墨扩散（LBM 类） | 独立离线后端 | 大 | **破坏**（历史依赖） | 不做 |
| **K-D AI 风格迁移** | 扩散模型逐帧风格化 | 插件层 | 中 | **不可复现** | 仅参考预览，不进导出 |

水墨的核心矛盾是**历史依赖**：墨会沿纸纤维继续扩散，逐帧独立重算会闪烁，时域累积则破坏 seek 与缓存键。唯一可行折中是"以几何 + 相机 + 帧参数为输入的确定性扩散函数"（固定迭代与种子，不读上一帧状态），代价是每帧完整求解。

另一个产品级约束：**水墨要求整帧共享同一张纸与同一套墨阶，几乎不能局部叠加在实拍上**，因此应做成"段落级风格预设"而非"片段级 effect"。

### 10.5 preset 枚举

§2 中的 `stylized` 简写应替换为具体谱系（渲染器侧只承担着色部分，边缘与媒介纹理仍走 `EffectOp`）：

```
shading_preset:
  pbr            物理基础渲染（默认）
  toon_flat      台阶光照 + 后处理描边         （T-A）
  toon_ramp      ramp 贴图 + 固定阴影          （T-B）
  gongbi_line    曲率线宽线描 + 分层平涂        （G-1）
  ink_post       边缘笔触 + 纸纹 + 墨阶         （K-A）

post_style（全部在 EffectOp，与 3D 解耦）:
  duotone / thermal / halftone / riso / pixel / wireframe
  blueprint / glitch / crt / film / silhouette / double_exposure
```

**纯后处理即可落地的十二项**（不碰渲染器、不需新资产）：双色调、热成像伪彩、半调网点、Risograph、像素画、线框、蓝图、故障、CRT/VHS、胶片模拟、剪影、双重曝光。均为 L1~L2、确定性可控。

### 10.6 三条实现约束

1. **像素类风格必须绑定输出分辨率**：像素画的网格若随 `raster_scale` 缩放，预览与导出的像素块大小会不一致，违背"预览即导出"。此类风格忽略预览降采样，按输出分辨率计算网格。
2. **一切抖动必须是确定性噪声**：铅笔抖动、停格微抖、CRT 噪声、飞白、boiling line，只能用 `hash(timestamp, pixel_coord)`，不得依赖帧序随机状态。
3. **照片级风格迁移不得进入导出路径**：不可复现、不可关键帧控制、权重与训练集许可存疑，只能作为参考预览。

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

---

## 15. 外部渲染器选型：Filament 可行性评估

### 15.1 基本情况

Filament 是 Google 的实时 PBR 渲染器（Android 系统级渲染引擎），**Apache-2.0**，许可无障碍。

| 能力 | 覆盖情况 |
|---|---|
| PBR（metallic-roughness）+ IBL（PMREM） | 原生 |
| CSM / PCF 阴影、SSAO | 原生 |
| Bloom、ACES 色调映射、景深、FXAA/TAA | 原生 |
| glTF 2.0 加载（`gltfio`，含完整 PBR 材质） | 原生 |
| HDRI → IBL 预过滤工具（`cmgen`） | 原生（离线工具） |
| 材质系统 | `.mat` DSL，需用 `matc` **离线编译**成二进制包 |
| 后端 | OpenGL / GLES / Vulkan / Metal（Metal 成熟度待核验） |

### 15.2 对照落地阶段

| 阶段 | 直接提供 | 还需自建 | 判定 |
|---|---|---|---|
| **S1** 几何 + 相机 + 基础着色 | 全部 | 场景描述到 API 的映射 | **白送** |
| **S2** glTF + PBR + 方向光 + 阴影 | `gltfio` + 阴影系统 | 资产校验、纹理打包策略 | **白送** |
| **S3** IBL + Bloom | `cmgen` + 后处理链 | HDRI 进构建流程（仍依赖 EXR） | **基本白送** |
| **S4** depth / normal 多出口 | 无原生 AOV 概念 | 自定义 `.mat` 输出到 MRT，并适配 `RenderTarget` | **要改框架** |
| **S5** NPR 风格化 | 材质 DSL 可写自定义分支 | 需绕开 PBR shading model；后处理链偏固定 | **要改框架且别扭** |
| **S6** 相机关键帧 + DoF + 运动模糊 | 相机与 DoF 有；**运动模糊无内建** | 相机动画用自有数据；运动模糊需自研 | **部分** |

要点：S5 的困难不在"能不能写着色器"，而在**目标与框架的设计意图相反**——Filament 为物理正确而设计，而 NPR 要绕开物理。这类长期对抗的维护成本高于自研。

### 15.3 四个结构性摩擦

1. **两套渲染设备**。YACut 已有自己的 Vulkan/Metal device 与零拷贝管线，Filament 自带 backend 与 device。同一 GPU 上两个 device 无法零拷贝互通，只有三条路：让 Filament 接管（重构现有管线）；跨设备共享句柄（external memory，跨平台复杂）；中间拷贝/回读（丧失零回读优势）。
2. **着色器必须离线编译**。每种 NPR 风格都是一套材质，需 `matc` 离线编译并打进资源包，**无法运行时生成**——与"agent 动态生成风格"的产品设想直接冲突；自研光栅器的运行时 GLSL/SPIR-V 编译反而更灵活。
3. **色彩管线双头**。Filament 自带 tone mapping 与色彩分级 LUT，而 YACut 已有 OCIO/ACES 全链路与 `RGBA16F` 工作空间。两者叠加会导致 **ACES 被应用两次**，对比度与高光失真。必须旁路其 tonemap 输出线性 HDR，是否可完全旁路需实测。
4. **线程与生命周期模型**。Filament 有内部引擎线程与帧调度，YACut 是协程 + `run_on` + `EpochBarrier` 治理。取消、超时、资源释放语义需对齐，隐藏成本易被低估。

### 15.4 两种集成姿态

| 姿态 | 做法 | 优点 | 代价 |
|---|---|---|---|
| **A. 进程外离线渲染**（建议先走） | Filament 编独立 renderer，读场景 JSON，输出 PNG/EXR 序列；YACut 只做时间线与合成 | 设备冲突归零、色彩由自己控制、崩溃隔离、不动 RenderPlan | 无法实时预览（L5）；需维护场景描述一致性 |
| **B. 进程内接管** | Filament 作为 `IScene3DRenderer` 实现，经 `RenderTarget` 出纹理 | 可实时预览 | 四项摩擦全部承担；且 Filament 场景是重资源对象，与 §4 的纯数据不变量难以对齐 |

姿态 A 天然符合 §4 的不变量：`RenderPlan` 保持纯数据，3D 作为"离线烘焙的素材来源"，框架风险被隔离在进程边界外。

### 15.5 自研时可复用的部分

即使不链接 Filament，其工具仍可用（Apache-2.0）：

- **`cmgen`**：HDRI → IBL 预过滤环境贴图，可在资产构建期调用，省掉最容易写错的 PMREM 实现。
- **`gltfio` 的材质映射策略**：glTF 到内部材质的映射表，可作实现参考。
- **`.mat` 的 shading model 组织方式**：对 NPR 预设的分层设计有借鉴价值。

### 15.6 选型建议

```
1. 先自研 S1（单 quad + 相机），验证 RenderPlan 接入是否顺畅   ← 无论选谁都要做
2. S2/S3 若需快速出图 → Filament 进程外离线渲染
3. S4/S5（多出口 + NPR）→ 自研最小光栅器（需要运行时着色器）
4. 若"预览也必须实时 3D" → 自研是唯一解，Filament 只做烘焙
```

**判断标准**：能否接受"3D 只出现在导出、预览看代理"。能 → Filament 进程外最省事；不能 → 自研，Filament 只借 `cmgen`。

### 15.7 待核验

1. Filament 的 `RenderTarget` 能否完全旁路 tone mapping 与色彩分级，直接输出线性 `RGBA16F`（决定色彩双头问题是否可解）。
2. 目标版本（含 Metal 后端）是否满足 iOS/macOS 的 EDR/HDR 输出。
3. 材质离线编译是否可接受"风格变更需重新构建资源包"——直接影响 agent 动态生成风格的产品设想。
