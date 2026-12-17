# 特种设备（无人机 / 全景 / 运动相机）工作流与色彩支持预研记录

> **状态**：预研记录（尚未落码）  
> **覆盖设备生态**：DJI（无人机 / Pocket / Action / Ronin）、Insta360（全景 / 运动相机）、GoPro  
> **关联模块**：`yacut::core`、`yacut::hal`、`yacut::ffmpeg`、`yacut::editor`  
> **关联文档**：[workflow_and_export_presets.md](workflow_and_export_presets.md)、[media_format_support_matrix.md](media_format_support_matrix.md)、[roadmap.md](roadmap.md)

---

## 1. 预研背景

无人机（DJI）与全景/运动相机（Insta360、GoPro）是互联网创作者（YouTube / 抖音 / TikTok / B站）的核心素材来源。这类设备在**色彩编码、代理文件、球面投影与机内防抖**上与传统电影机（ARRI / RED / Sony）及手机有明显差异。本文记录其行业事实工作流、与 YACut 现有架构的映射关系，以及明确的“做与不做”工程边界。

---

## 2. 主流特种设备工作流与色彩标准

### 2.1 DJI（大疆）

| 色彩 / 录制模式 | 典型机型 | 底层本质 | 行业标准工作流 | YACut 现状 |
| --- | --- | --- | --- | --- |
| **`D-Log` + `D-Gamut`** | Inspire 3 / Ronin 4D / Mavic 3 Pro Cine | 公开数学传递函数与色度矩阵，已进入 ACES / OCIO 官方 IDT | `D-Log / D-Gamut` → ACES IDT → `ACEScg` 合成调色 → ODT 输出 | **已原生支持**（`ColorPrimaries::dji_d_gamut` + `TransferFunction::d_log`） |
| **`D-Log M`** | Osmo Pocket 3 / Action 4·5 / Mini 4 Pro / Air 3 | **非标准数学 Log**（无 ACES IDT），本质为 Rec.709 色域 + 定制平坦曲线（10-bit HEVC） | **禁止套用 `D-Log` IDT**；须在 Rec.709 管线下挂 DJI 官方 `D-Log M to Rec.709` `.cube` 3D LUT | 需补片段级 Input `.cube` LUT（见第 3 节） |
| **`HLG`（10-bit BT.2020）** | Pocket 3 / Mavic 等 | 标准 ARIB STD-B67 10-bit HDR | BT.2020 HLG 直通或 BT.2390 映射至 SDR | **已原生支持** |
| **Apple ProRes 422 HQ / 4444 XQ** | Mavic 3 Cine / Inspire 3 / Ronin 4D | 10-bit 专业中间母版 | 原生剪辑与导出 | **已原生支持** |
| **机内代理 `.LRF` / 陀螺仪 `djmd`** | 消费级无人机 / Action / Avata | `.LRF` 为 720p H.264 MP4 代理；`djmd` 为私有 IMU 元数据轨 | 代理剪辑；后期防抖由 **Gyroflow** / DJI 官方工具预处理 | IMU 防抖不在引擎核心边界内 |

### 2.2 Insta360（影石）与 GoPro

| 设备 / 模式 | 原始格式与特征 | 行业标准工作流 | 关键技术点 |
| --- | --- | --- | --- |
| **Insta360 360° 全景（X3/X4/X5）** | `.insv`（双鱼眼 HEVC/H.264 + 私有标定与 IMU 元数据）+ `.lrv` 代理 | **强制两段式**：① Insta360 Studio / 官方插件完成**双鱼眼缝合 + FlowState 水平锁定**；② 导出平面 Reframe 成片，或导出 2:1 Equirectangular 全景进入 NLE | 真 360° 交付须注入公开球面元数据（`sv3d`/`st3d`/`GSpherical`） |
| **Insta360 `I-Log`**（X4 / Ace Pro） | 非 ACES 平坦曲线，容器 `nclx` 多标注为普通 Rec.709 | 挂官方 `I-Log to Rec.709` `.cube` 3D LUT 还原 | 与 DJI `D-Log M` 同属片段级 Display-referred `.cube` LUT 管线 |
| **GoPro `GP-Log` + `GPMF`**（Hero 12/13） | 10-bit HEVC 平坦曲线 + 开源 GPMF 陀螺仪/GPS 元数据轨 + `.LRV` 代理 | 挂官方 `GP-Log to Rec.709` `.cube` LUT；防抖走 Gyroflow / ReelSteady | 同属片段级 Input `.cube` LUT 管线 |

---

## 3. 非 ACES 厂商色彩标准在 YACut 中的落地方案

YACut 底层 GPU（Vulkan `sampler3D` / Metal `texture3d`）与 CPU 管线已支持在单轨色转输入阶段挂载 3D LUT（`hal::ColorConvertRequest::color_lut`），**无需重写底层着色器**。针对 `D-Log M` / `I-Log` / `GP-Log` 等非 ACES 曲线，只需补齐以下 4 项控制面与烘焙衔接能力：

### 3.1 片段级（Per-Clip）输入色彩覆盖与 Input LUT
- **原因**：同一条时间线常混剪不同相机（如 Pocket 3 `D-Log M` + iPhone HLG + 普通 SDR），不能由全局 `EditorConfig::color_management` 一刀切。
- **方案**：在 `core::EffectParams`（及草稿 JSON 的 clip 属性）中扩展按 `(track, clip)` 绑定的：
  - `src_color_override`：强制覆盖容器缺失或错误标注的 `hal::ColorInfo`（如手动指定 `d_log`、`s_log3`、`bt709`）；
  - `input_lut_cube_path`（及可选 `lut_intensity`）：片段级 `.cube` 3D LUT 还原路径。
- 在 `ColorNormalizeOp` 阶段按片段查缓存并填充 `ColorConvertRequest::color_lut`。

### 3.2 Display-referred `.cube` LUT 与 `RGBA16F` 线性工作空间的正确衔接（关键防坑）
- 厂商官方还原 LUT（如 `D-Log M / I-Log / GP-Log to Rec.709.cube`）输入为**非线性 Log 编码 `[0,1]`**，输出为**非线性 Rec.709 Gamma `[0,1]`**；
- YACut 桌面端默认在 **`RGBA16F` 线性光空间**（Linear BT.709 / Display P3 / BT.2020 / ACEScg）进行合成与转场；
- 若直接将 `.cube` 输出当线性值送入合成器，会导致画面整体偏亮发白、透明叠加与转场公式失真；
- **烘焙融合方案**（CPU 一次性烘焙为 `BakedColorLut3D`，GPU 运行时零额外开销）：
  $$\text{非线性输入 } [0,1] \xrightarrow{\text{厂商 .cube LUT}} \text{Rec.709 Gamma} \xrightarrow{\text{BT.1886 EOTF}} \text{Linear Rec.709} \xrightarrow{3\times 3\text{ 色域矩阵}} \text{当前工作空间}$$
  - 若工作空间为 8-bit `BGRA8`，则省略后两步直接输出；
  - 若工作空间为 `RGBA16F` 线性空间，烘焙时一并完成 EOTF 与色域矩阵转换，使该素材可与 HDR / ACES / 普通 SDR 素材无缝混剪。

### 3.3 素材探测建议（非强制）
- `probe_media` 可选读取常见相机容器标签给出 `suggested_input_profile` 提示（供 UI / AI Agent 参考），但**绝不静默强套 LUT**，避免误判普通 Rec.709 模式素材。

### 3.4 资产与版权合规边界
- DJI / Insta360 / GoPro 官方 `.cube` 文件属于各厂商版权资产，**严禁直接打包进 YACut 仓库源码**；
- YACut 引擎仅提供加载机制、正确线性烘焙语义与命名 Preset 槽位，由宿主 App 或用户自行放入本地 `.cube` 文件。

---

## 4. Equirectangular（360° 全景）编辑能力与球面元数据预研

### 4.1 球面元数据标准（完全公开、免专利）

业界采用 Google 牵头开源的 **Spherical Video RFC** 两代公开规范：
- **V1（XML）**：MP4/MOV 视频轨 `uuid` box（固定 UUID `ffcc8263-f855-4a93-8814-587a02521fdd`），内含 `<GSpherical:*>` RDF/XML；
- **V2（二进制 Box，当前主流）**：MP4/MOV 视频轨 Sample Entry 下挂载 **`sv3d`**（Spherical Video Box：含投影类型 `equi`/`cbmp` 与初始视角 `prhd`）与 **`st3d`**（Stereoscopic 3D Box）；WebM/MKV 对应 Matroska `Projection` 元素；
- **FFmpeg 原生支持**：`libavformat` 已内置 V1/V2 的解封装与封装，统一暴露为流级 side data **`AV_PKT_DATA_SPHERICAL`（`AVSphericalMapping`）**，可直接复用 YACut 现有的 `OwnedSideData` 透传机制（与 HDR `mdcv`/`clli` 同路径）。

### 4.2 能力价值分级与架构取舍

| 能力项 | 价值判断 | 实现成本 | 结论与归属 |
| --- | --- | --- | --- |
| **360° → 平面 Reframe（虚拟运镜）** | **高价值**（90%+ 创作者输出 16:9 / 9:16 平面成片；且极契合 AI Agent 看全景抽帧后自动生成 `yaw/pitch/roll/fov` 跟拍运镜） | **极低**（单 Pass GPU Fragment Shader 反投影采样，零第三方依赖） | **推荐纳入** Milestone 3 内置 Effect 节点（配合关键帧动画） |
| **球面元数据 `sv3d`/`st3d` 探测与透传** | **中等实用**（保证 360° 视频裁剪拼接导出后仍被 YouTube 360 / VR 设备识别） | **极低**（复用 `OwnedSideData` + FFmpeg `AV_PKT_DATA_SPHERICAL`） | **可按需轻量补齐**（同步可选 2:1 Equirectangular 导出 Preset） |
| **重度真 360° 球面特效 / 球面文字 / VR 交互预览** | 投入产出比低（普通 2D 特效在两极畸变、±180° 接缝断裂，需重建整套球面坐标系特效生态） | **极高** | **明确不做** |
| **`.insv` 双鱼眼缝合 / 机内 IMU 陀螺仪防抖** | 强绑定各家镜头光学标定与私有二进制流，行业通用由厂商工具 / Gyroflow 预处理 | **极高且维护脆弱** | **明确不做** |

### 4.3 Equirectangular 摄像机运镜映射（Reframe）工程实现要点

核心映射为单 Pass 光线反投影（Ray-casting），将输出像素坐标按目标画幅宽高比与 `FOV` 转成相机射线 $\vec{d}_{\text{cam}}$，经 `Yaw / Pitch / Roll` 旋转至世界球面空间 $\vec{d}_{\text{world}} = (X, Y, Z)$，再映射为经纬度 UV 采样 2:1 全景纹理：

$$u = \frac{\text{atan2}(X, Z)}{2\pi} + 0.5, \qquad v = \frac{\arcsin(Y)}{\pi} + 0.5$$

算法本身零第三方依赖、计算开销极低，但要达到产品级画质与顺滑运镜，架构与实现上需重点处理以下 4 项工程要点：

1. **显存与带宽控制（严禁为 8K 全景分配全尺寸 `RGBA16F` 中间缓冲）**
   - 5.7K / 8K 全景输入若先在 `ColorNormalizeOp` 转成同尺寸 8K `RGBA16F` 中间纹理，单帧即占 ~256 MB 显存，极易导致纹理池 OOM；
   - **约束**：Reframe 节点须直接以**目标画布尺寸**（如 1920×1080 / 1080×1920）作为输出 RenderTarget，优先在色转阶段与投影采样融合（直接采样硬解零拷贝的 NV12/P010 纹理并输出目标画布尺寸），将中间显存开销降低一个数量级。
2. **±180° 经度接缝伪影与极点锯齿修正**
   - 经度 $u$ 跨越 `0.999 → 0.001` 时，GPU 自动屏幕导数 `dFdx(u)` 会发生跳变并触发最粗糙 Mipmap，产生 1 像素竖直模糊黑线；天顶/地底两极（$\pm 90^\circ$）易出现摩尔纹闪烁；
   - **解法**：纹理水平寻址用 `Repeat`、垂直用 `ClampToEdge`，并在 Fragment Shader 中对跨周期导数做连续化修正后使用显式梯度采样（`textureGrad` / Metal `gradient2d`）。
3. **关键帧运镜插值：四元数 SLERP 防绕远路与万向节死锁**
   - 直接线性插值欧拉角会在 `Yaw` 跨 ±180° 时反向甩 340°，在 `Pitch` 逼近 $\pm 90^\circ$ 时触发万向节死锁（Gimbal Lock）；
   - **解法**：对外 API / 草稿 JSON / AI Agent 仍暴露直观的 `(yaw, pitch, roll, fov)`，引擎内部关键帧插值统一转为**四元数（Quaternion）+ SLERP**，确保最短路径与平滑过渡。
4. **超广角 / 小行星投影与运动模糊（可选增强）**
   - 普通透视投影（Rectilinear）在 `FOV > 110°` 时边缘拉伸严重，可在同一 Shader 中增加 `stereographic_blend` 参数在透视投影与**球极投影（Stereographic / Tiny Planet）**之间连续插值；
   - 快速甩镜时的方向性运动模糊可通过按 Shutter Angle 对旋转矩阵做 4–8 次时间偏移多采样实现，无需额外 Pass。

