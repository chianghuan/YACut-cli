# YACut 色彩管理与色彩科学工程文档

> **适用范围**：`yacut::core`、`yacut::hal`、`yacut::ffmpeg`、`yacut::editor`、`yacut::platform::{apple,macos,vulkan,windows}`  
> **关联文档**：[workflow_and_export_presets.md](workflow_and_export_presets.md)、[specialty_devices_research.md](specialty_devices_research.md)、[known_issues_2026-12-17.md](known_issues_2026-12-17.md)

---

## 1. 总体色彩架构与端到端数据流

YACut 采用**显式元数据驱动、线性光合成、单一数学事实源（SSOT）**的跨平台色彩管线架构：

- **元数据逐跳携带**：解封装与探测阶段将容器/码流级色彩标签（CICP / `colr`）、ICC Profile、HDR 静态元数据（`mdcv` / `clli`）与 Dolby Vision 配置统一映射为与平台无关的 `hal::ColorInfo`、`hal::HdrStaticMetadata` 与 `hal::DolbyVisionInfo`，贯穿 `Demux → Decode → Normalize(IDT) → Compose → Present(Display ODT) / Export(Export ODT)` 全链路，禁止下游按平台猜测色彩语义。
- **跨后端数学一致**：YUV↔RGB 矩阵、精确 EOTF/OETF、BT.2390 色调映射、Bradford 色度适应（CAT）与 ACEScct Log Shaper 统一定义在 `src/yacut/core/color_math.hpp`，供 CPU、Metal（MSL）与 Vulkan（GLSL）共同对齐。
- **解析路径与 3D LUT 路径解耦**：常规 SDR/HDR 工作空间走零编译膨胀的解析着色器；电影级 ACES 2.0（OpenColorIO v2）与外部 `.cube` 创意 LUT 统一在 CPU 侧一次性烘焙为 `BakedColorLut3D`（默认 `65³` + ACEScct Log Shaper），GPU 侧以固定 `sampler3D` / `texture3d` 硬件三线性采样执行。

### 1.1 端到端色彩数据流

```mermaid
flowchart LR
    subgraph Ingest["1. 解封装与探测 (FFmpeg / ImageIO)"]
        A1["容器/码流探测\nCICP · colr · mdcv/clli · dovi_conf"]
        A2["静态图软解\nICC v2/v4 Matrix-Shaper · CICP"]
        A3{"Dolby Vision\nProfile 5?"}
        A4["拒绝解码\nunsupported_format"]
    end

    subgraph IDT["2. 输入归一化 ColorNormalizeOp (IDT)"]
        B1["YUV→RGB 矩阵\n8-bit / P010 MSB / 10-bit LSB"]
        B2["EOTF / Log IDT\n解析 EOTF+BT.2390 或\nOCIO 65³ 3D LUT (ACEScct)"]
        B3["线性色域 3×3 矩阵\nBradford CAT (D65↔D60)\n+ 亮度保持软裁剪"]
        B4["Alpha 归一化\nStraight → Premultiplied"]
    end

    subgraph Work["3. 工作空间与合成 (Compositor)"]
        C1["WorkingColorSpace\nbt709_sdr / display_p3 /\nbt2020_hdr (1.0=203 nits) /\naces_cg (AP1 D60)"]
        C2["WorkingPrecision\nRGBA16F Linear (桌面默认)\nBGRA8 (移动端默认/回落)"]
    end

    subgraph Display["4. 实时预览 Display ODT"]
        D1["macOS Metal EDR\nRGBA16F ExtendedLinear*\n(headroom > 1.01)"]
        D2["Vulkan HDR10 PQ\nA2B10G10R10 + ST.2084\n+ VK_EXT_hdr_metadata"]
        D3["Vulkan scRGB\nRGBA16F Extended sRGB\n× (203/80 = 2.5375)"]
        D4["SDR 上屏 + 校色\nBT.2390 软滚降 + TPDF 抖动\nWindows WCS 33³ ICC 3D LUT"]
    end

    subgraph Export["5. 离线导出与抓帧 Export ODT"]
        E1["输出 ODT 变换\n解析 OETF/PQ/HLG 或\nOCIO/Cube 65³ 3D LUT"]
        E2["Apple 零拷贝 / Metal Compute\nCVPixelBuffer NV12/P010/P210\n+ CVBuffer 色彩附件"]
        E3["Vulkan GPU Compute & 零拷贝导出\nreadback.comp (U8/NV12/P010 ODT 3D LUT + HDR)\n+ export_platform_buffer() (D3D11 NT Handle / DMA-BUF)"]
        E4["编码器 VUI & Muxer 封装\ncolr nclx · mdcv (ST.2086) · clli"]
    end

    A1 --> A3
    A3 -- "是 (IPTPQc2)" --> A4
    A3 -- "否 (SDR/HDR/DV 8.x)" --> B1
    A2 --> B4
    B1 --> B2 --> B3 --> B4 --> C1
    C1 --- C2
    C2 --> D1
    C2 --> D2
    C2 --> D3
    C2 --> D4
    C2 --> E1
    E1 --> E2 --> E4
    E1 --> E3 --> E4
```

---

## 2. 色彩模型与元数据体系

核心色彩类型（`ColorInfo`、`HdrStaticMetadata` 及相关枚举）定义于 `src/yacut/core/video_types.hpp`，并由 `src/yacut/hal/media_info.hpp` 重导出；FFmpeg 枚举与 side data 映射收敛于 `src/yacut/ffmpeg/color_mapping.hpp`（禁止被公开头包含）。

### 2.1 `hal::ColorInfo` 与核心枚举

`hal::ColorInfo` 完整描述一帧图像或渲染表面的色彩空间属性：

| 字段 | 类型 | 枚举值与工程含义 |
| --- | --- | --- |
| `primaries` | `hal::ColorPrimaries` | `unspecified`、`bt709`、`bt601`、`display_p3`、`bt2020`、`aces_ap0`（ST 2065-1, D60）、`aces_ap1`（ACEScg/cc/cct, D60）、`s_gamut3_cine`、`arri_wide_gamut3`、`arri_wide_gamut4`、`red_wide_gamut_rgb`、`dji_d_gamut`（共 12 项） |
| `transfer` | `hal::TransferFunction` | `unspecified`、`sdr`（BT.709/BT.1886）、`srgb`、`linear`、`pq`（SMPTE ST 2084）、`hlg`（ARIB STD-B67）、`aces_cc`、`aces_cct`、`apple_log`、`s_log3`、`arri_logc3`、`arri_logc4`、`canon_log2`、`v_log`、`d_log`（共 15 项） |
| `matrix` | `hal::MatrixCoefficients` | `identity`（RGB 直通，默认）、`bt709`、`bt601`、`bt2020_ncl`、`smpte2085`、`unspecified` |
| `range` | `hal::ColorRange` | `unspecified`、`limited`（MPEG 16–235 / 64–940）、`full`（JPEG 0–255 / 0–1023） |
| `bit_depth` | `hal::BitDepth` | `unknown(0)`、`bit8(8)`、`bit10(10)`、`bit12(12)`、`float16(16)` |
| `alpha` | `hal::AlphaMode` | `straight`（外部素材与 Alpha 导出默认）、`premultiplied`（引擎内部工作空间统一约定） |

- **HDR 判定准则**：`ColorInfo::hdr()` 严格仅由传递函数判定（`transfer == pq || transfer == hlg`），不与色域或位深混淆（例如 10-bit BT.2020 SDR 或 10-bit Display P3 不会被误判为 HDR）。
- **字段补全策略**：
  - 解码帧与流头合并：`merge_unspecified_color(frame_ci, stream_ci)` 优先保留帧级显式标签，仅以流头补全 `unspecified` 字段；
  - 编码器输入归一化：`normalize_encoder_color()` 对未指定字段补全为 `BT.709 / SDR / BT.709 Matrix / Limited / default_bit_depth`；
  - YUVJ 兼容：`map_av_color_range()` 自动将 `AV_PIX_FMT_YUVJ420P/422P/444P/440P` 识别为 `ColorRange::full`。

### 2.2 HDR 静态元数据与 `OwnedSideData` 透传

- `hal::HdrStaticMetadata` 记录 4 项静态亮度参数（单位 `nits` / `cd/m²`）：
  - `max_content_light_level`（MaxCLL）
  - `max_frame_average_light_level`（MaxFALL）
  - `mastering_max_luminance`（母版最大亮度）
  - `mastering_min_luminance`（母版最小亮度）
- 提取来源覆盖两级：
  1. 帧级 side data：`extract_frame_hdr_metadata(const AVFrame*)` 读取 `AV_FRAME_DATA_CONTENT_LIGHT_LEVEL` 与 `AV_FRAME_DATA_MASTERING_DISPLAY_METADATA`；
  2. 流级 side data：`extract_coded_side_data()` 从 `AVCodecParameters::coded_side_data` 解析 `AV_PKT_DATA_CONTENT_LIGHT_LEVEL`、`AV_PKT_DATA_MASTERING_DISPLAY_METADATA` 及 `AV_PKT_DATA_DOVI_CONF`，并同步保留原始字节至 `hal::OwnedSideData`。

### 2.3 Dolby Vision 兼容策略（Profile 8.x vs Profile 5）

`hal::DolbyVisionInfo` 由 `AV_PKT_DATA_DOVI_CONF`（`AVDOVIDecoderConfigurationRecord`）提取，包含 `profile`、`level`、`bl_signal_compatibility_id` 及 `rpu_present` / `el_present` / `bl_present` 标志：

- **Profile 8.x（如 iPhone HDR 录制的 Profile 8.4 HLG、Profile 8.1 HDR10 PQ）**：具备标准向后兼容基底层（BL），引擎按基底层 `ColorInfo`（HLG/PQ + BT.2020）常规硬解与色彩管理，可完整进入 HDR 直通或 BT.2390 映射管线。
- **Profile 5（`is_proprietary_profile5() == true`）**：采用杜比专有 **IPTPQc2** 色彩空间，无兼容的 SDR/HLG/PQ 基底层；若按常规 YCbCr 解码会产生严重紫绿花屏。因此在 `src/yacut/editor/clip_decode_session.cpp` 打开流阶段即**显式拒绝**并返回 `core::ErrorCode::unsupported_format`。

### 2.4 无外部依赖 ICC v2/v4 解析与软图还原

`src/yacut/core/icc_profile.{hpp,cpp}` 实现零第三方依赖的 **ICC v2/v4 RGB Matrix-Shaper** 解析器，供无系统 ICC 引擎的跨平台静态图软解码器（`src/yacut/ffmpeg/soft_image_decoder.cpp`）还原 Display P3、AdobeRGB 等广色域图片：

- **校验与标签解析**：校验 128B 头部魔数 `'acsp'`、色彩空间 `'RGB '` 与 PCS `'XYZ '`；提取 `rXYZ` / `gXYZ` / `bXYZ`（`s15Fixed16`）与 `rTRC` / `gTRC` / `bTRC`。
- **TRC 曲线支持**：
  - `curv`：`count == 0`（恒等线性）、`count == 1`（`u8Fixed8` 单值 Gamma）、`count ∈ [2, 65536]`（16-bit 线性插值 LUT）；
  - `para`：完整支持 ICC v4 Parametric Curve **Type 0–4**（1 / 3 / 4 / 5 / 7 个 `s15Fixed16` 参数）。
- **矩阵合成与快速直通**：
  - 按 ICC.1-2022 Annex E 构造 **Bradford D50 → D65** 色度适应矩阵，与 `XYZ_D65 → Linear sRGB` 预乘为单次 3×3 矩阵 `rgb_to_linear_srgb`；
  - `is_effectively_srgb()`（矩阵容差 `0.015`、TRC 容差 `0.015`）识别标准 sRGB ICC 并跳过像素遍历；
  - `apply_icc_to_bgra8()` 执行 256 项 TRC 查表 → 3×3 矩阵 → `gamut_clip_preserve_luma_bt709` 亮度保持色域裁剪 → 4096 项 sRGB OETF 查表，支持 Straight / Premultiplied Alpha 处理。
- **与 CICP 的协作**：在 `soft_image_decoder.cpp` 中，若图片携带 HDR 传递函数（如 10-bit PQ/HLG AVIF/HEIC）则由内联 `InlineColorPipeline` 直接完成 BT.2390 色调映射与色域转换；否则优先应用嵌入 ICC Profile，无 ICC 时再回退 CICP 广色域矩阵，统一输出 `BT.709 / sRGB / Full / Straight Alpha` BGRA8。

---

## 3. 工作色彩空间与精度体系

工作空间配置定义于 `src/yacut/editor/editor.hpp`，初始化解析逻辑位于 `src/yacut/editor/editor.cpp`。

### 3.1 `WorkingPrecision`（工作精度）

| 枚举值 | 行为与回落规则 |
| --- | --- |
| `WorkingPrecision::auto_detect`（默认） | 桌面端（macOS / Windows / Linux）默认 `float16`（`RGBA16F` 线性）；移动端（`__ANDROID__` / `TARGET_OS_IPHONE`）默认 `bit8`（`BGRA8`）；但若 `WorkingColorSpace` 为 `bt2020_hdr` 或 `aces_cg`，即使在 `auto_detect` 下也会强制请求 `float16` |
| `WorkingPrecision::bit8` | 8-bit 整数工作空间（`BGRA8 Premultiplied`），低带宽低显存 |
| `WorkingPrecision::float16` | 16-bit 半精度浮点线性工作空间（`RGBA16F Linear Premultiplied`）；当 GPU 渲染器不可用或不支持时自动回落 `bit8` |

### 3.2 `WorkingColorSpace`（工作色彩空间）

| 枚举值 | 内部原色 (`working_primaries`) | HDR 线性直通 (`working_hdr_passthrough`) | 亮度约定与行为说明 |
| --- | --- | --- | --- |
| `bt709_sdr`（默认） | `ColorPrimaries::bt709` (D65) | `false` | 标准互联网 SDR 剪辑。HDR（PQ/HLG）输入在 `ColorNormalizeOp` 阶段经 MaxRGB BT.2390 映射至 `[0, 1]`（参考白 `203 nits = 1.0`） |
| `display_p3` | `ColorPrimaries::display_p3` (D65) | `false` | 消费级广色域空间（Apple 生态），GPU `float16` 下在线性 Display P3 空间合成 |
| `bt2020_hdr` | `ColorPrimaries::bt2020` (D65) | `true` | **HDR 直通工作空间**：`RGBA16F` 线性光，以 **ITU-R BT.2408 `1.0 == 203 nits`** 为基准；PQ/HLG 输入保留 `> 1.0` 线性高光不做 BT.2390 压缩（如 1000 nits ≈ `4.926`），SDR 输入按 203 nits 基准线性映射至 BT.2020 |
| `aces_cg` | `ColorPrimaries::aces_ap1` (D60) | `true` | **电影工业场景线性空间**（`ACEScg` AP1 D60 + `RGBA16F`）：自动激活 `IColorManagementBackend`（桌面默认 OCIO v2 内置 ACES 2.0 Studio/CG 配置；移动端走内置 Bradford CAT 轻量后端） |

> 激活色彩管理后端的判定条件 `wants_color_management()`：满足 `working_color_space == aces_cg`、`color_management.enabled == true`、`ocio_config_path` 非空、`creative_lut_cube_path` 非空四者之一即自动创建。`YACutEditor::clone()` 共享只读 `color_backend` 实例，支持桌面端边播边后台导出。

### 3.3 `ColorNormalizeOp` 归一化与 Alpha 约定

`src/yacut/editor/ops/color_normalize_op.cpp` 是每条解码轨道进入合成器前的唯一色彩入口：

1. **GPU 零回读主路径**：当 `IColorConvertRenderer::supports_input(*gpu_fmt)` 为真时（Metal 与 Vulkan 均支持 `nv12`、`p010`、`yuv420p/422p/444p`、`yuva420p/422p/444p` 及对应 `10le`、`bgra8`、`rgba8`），直接导入外部纹理，单 Pass 片元着色器内一次性完成：朝向/SAR UV 变换 → YUV→RGB → EOTF / IDT 3D LUT / BT.2390 → Bradford 3×3 色域矩阵 → Straight 转 Premultiplied Alpha，直接产出 `working_format()`（`rgba16f` 或 `bgra8`）。
2. **输入 3D LUT 绑定条件**：仅当 `runtime.color_backend != nullptr` 且 `output_format == hal::PixelFormat::rgba16f` 时，调用 `bake_input_lut(pkt->color, req.output_color.primaries)` 并注入 `ColorConvertRequest::color_lut`。
3. **CPU 兜底路径**：针对 GPU 不可用或不支持的格式，提供 8-bit Q13 SIMD（`yuv420_to_rgb32`）、10-bit 高精度标量（`convert_10bit_yuv_to_bgra_cpu`）与 `apply_color_and_premult_bgra_cpu`，与 GPU 共享同一 `color_math.hpp` 数学语义；若挂载了 GPU 渲染器且处于 `rgba16f` 工作空间，会在上传后补一次 GPU 线性化转换。
4. **两层正交原则**：如 [workflow_and_export_presets.md](workflow_and_export_presets.md) 所述，Editor 工作空间（Workflow）与导出目标规格（Export）完全正交——同一份 `aces_cg` 或 `bt2020_hdr` 工程可无损复用并分别导出 HDR10、HLG、SDR 与 ProRes 中间母版。

---

## 4. 色彩数学单一事实源（`color_math.hpp`）

`src/yacut/core/color_math.hpp` 零平台依赖，作为 CPU、Metal MSL 与 Vulkan GLSL 的唯一公式与常量真值。

### 4.1 共享传递函数编码（`TransferCode`）

CPU 与 GPU Shader 共享 3-bit 编码值（范围 `0..7`）：

| 编码值 | 常量 | 对应 `hal::TransferFunction` |
| --- | --- | --- |
| `0` | `kTransferLinear` | `linear` |
| `1` | `kTransferBt709` | `sdr`、`unspecified` 及默认回退 |
| `2` | `kTransferSrgb` | `srgb` |
| `3` | `kTransferPq` | `pq`（HDR） |
| `4` | `kTransferHlg` | `hlg`（HDR） |

### 4.2 YUV ↔ RGB 矩阵与多精度位深缩放

- **亮度权重 `luma_weights_for_matrix()`**：
  - **BT.601**：$K_r = 0.2990,\; K_g = 0.5870,\; K_b = 0.1140$
  - **BT.709**（默认）：$K_r = 0.2126,\; K_g = 0.7152,\; K_b = 0.0722$
  - **BT.2020 NCL**：$K_r = 0.2627,\; K_g = 0.6780,\; K_b = 0.0593$
- **GPU/浮点归一化采样乘子（`YuvToRgbCoeffs::sample_scale`）**：
  - **8-bit（NV12 / YUV420P 等）**：`sample_scale = 1.0`，Limited 偏移 `16/255`，缩放 `255/219`（Y）与 `255/224`（CbCr），色度零点 `128/255`。
  - **10-bit P010（MSB 左对齐至 16-bit 高 10 位）**：`sample_scale = 65535.0 / 65472.0`（补偿低 6 位补零的最大有效值 `1023 << 6 = 65472`）。
  - **10-bit 平面格式（YUV420P10LE 等 LSB 右对齐）**：`sample_scale = 65535.0 / 1023.0`。
  - 10-bit 统一 Limited 偏移 `64/1023`，缩放 `1023/876`（Y）与 `1023/896`（CbCr），色度零点 `512/1023`。
- **定点加速系数**：
  - `yuv_to_rgb_q13()`：Q13（`×8192`）定点矩阵，供 CPU SIMD `yuv420_to_rgb32` 消费；
  - `rgb_to_yuv_fixed_q8()`：Q8（`×256`）8-bit 整数定点矩阵（覆盖 BT.601 / BT.709 / BT.2020 NCL × Limited / Full），供软硬编兜底路径共用。

### 4.3 精确 EOTF / OETF（严格区分 sRGB 与 BT.709）

- **sRGB（IEC 61966-2-1）**：断点 `0.04045`（解码）/ `0.0031308`（编码），线性斜率 `12.92`，幂次 `2.4`。
- **BT.709-6**：断点 `0.081`（解码）/ `0.018`（编码），线性斜率 `4.5`，幂次 `1/0.45`（解码）/ `0.45`（编码）。
- **SMPTE ST 2084 (PQ)**：`pq_to_nits()` 与 `nits_to_pq()`，物理绝对亮度域 `[0, 10000] nits`，常量 $m_1 = \frac{2610}{16384},\; m_2 = \frac{2523}{4096}\times 128,\; c_1 = \frac{3424}{4096},\; c_2 = \frac{2413}{4096}\times 32,\; c_3 = \frac{2392}{4096}\times 32$。
- **ARIB STD-B67 / ITU-R BT.2100 (HLG)**：
  - 逆 OETF `hlg_oetf_inverse()`（分段点 `0.5`，$a=0.17883277,\; b=0.28466892,\; c=0.55991073$）；
  - 正向 OOTF `hlg_rgb_to_nits()`：名义峰值 `kHlgNominalPeakNits = 1000.0 nits`，系统 $\gamma = 1.2$（$Y_s = 0.2627 R_s + 0.6780 G_s + 0.0593 B_s$，$\text{OOTF} = 1000 \cdot Y_s^{0.2}$），使得 **75% HLG 信号精确对应 203 nits**（符合 ITU-R BT.2408）；
  - 逆向 OOTF + OETF `nits_to_hlg_rgb()`：由 $Y_d = Y_s^{1.2} \Rightarrow Y_s^{-0.2} = Y_d^{-1/6}$ 反算场景线性光后再应用 `hlg_oetf()`。
- **CPU 1D LUT 加速表（`TransferLuts`）**：线程安全懒初始化，预计算 256 项 `u8 → linear` 与 4096 项 `linear → u8`（sRGB 与 BT.709 各一套）。

### 4.4 ITU-R BT.2390 HDR → SDR 色调映射

- **有效源峰值推算 `effective_hdr_peak_nits()`**：
  - HLG 固定返回 `1000.0 nits`；
  - PQ 依次检查 `MaxCLL` → `mastering_max_luminance`（有效区间 `(203, 10000] nits`），缺失或越界时默认 `1000.0 nits`。
- **PQ 感知域 Hermite 软膝映射 `bt2390_tonemap_nits()`**：
  1. 以 `kSdrReferenceWhiteNits = 203.0 nits`（BT.2408）为目标上限，将源亮度与目标上限转入 PQ 感知域；
  2. 归一化 $E_2 = \min(E_1 / E_{\text{src\_max}}, 1)$，$\text{maxLum} = E_{\text{dst\_max}} / E_{\text{src\_max}}$；
  3. 软膝起点 $K_S = \max(0, 1.5 \cdot \text{maxLum} - 0.5)$；当 $E_2 > K_S$ 时以三次 Hermite 样条平滑滚降至 $\text{maxLum}$，再反算回物理亮度 `[0, 203] nits`。
- **MaxRGB 保色相缩放**：`hdr_to_sdr_linear_rgb()` 与 `linear_to_encoded_rgb()` 对像素最大通道 $\text{peak} = \max(R, G, B)$ 执行 BT.2390 映射后，以统一比例 $\text{scale} = \frac{\text{mapped\_nits}}{\text{peak\_nits}}$ 等比缩放三通道，避免逐通道裁剪引起的色相偏移（如高光黄化）。对于 `[0, 1]` 内的常规 SDR 像素，`linear_to_encoded_rgb()` 保持完全无损直通。

### 4.5 Bradford CAT 与编译期色域矩阵表

- `primary_xy()` 收录全部 11 组已知色域的 CIE xy 三原色与白点坐标（`aces_ap0` 与 `aces_ap1` 使用 **D60** `(0.32168, 0.33767)`，其余均使用 **D65** `(0.3127, 0.3290)`）。
- `bradford_cat_matrix()` 使用标准 Bradford 视锥响应矩阵计算 $\mathbf{M}_{\text{CAT}} = \mathbf{M}_B^{-1} \cdot \text{diag}(c_{\text{dst}} / c_{\text{src}}) \cdot \mathbf{M}_B$；源与目标白点一致（差值 `< 1e-7`）时直接返回精确单位阵。
- `kGamutMatrixTable` 为 `constexpr` 编译期预计算二维表（尺寸 `12 × 12`），运行时 `gamut_matrix(src, dst)` 为 $O(1)$ 零开销查表。

### 4.6 亮度保持软色域裁剪

宽色域（如 BT.2020 / Display P3）经 3×3 矩阵转入 BT.709 时，高饱和色彩会产生负通道。`gamut_clip_preserve_luma_bt709()` 不做简单 `clamp(0, 1)`，而是计算 BT.709 线性亮度 $Y = \max(0.2126 R + 0.7152 G + 0.0722 B, 0)$，当 $\min(R, G, B) < 0$ 时按 $t = \frac{Y}{Y - \min(R, G, B)}$ 将 RGB 沿等亮度线向灰轴 $(Y, Y, Y)$ 插值，确保色相与亮度平滑无突变。

### 4.7 ACEScct 对数整形曲线（Log Shaper）

`acescct_encode()` / `acescct_decode()` 实现 ACES S-2016-001 规范：

- 线性切点 `kAcesCctLinCut = 0.0078125`（$2^{-7}$），斜率 `kAcesCctA = 10.5402377416545`，截距 `kAcesCctB = 0.0729055341958355`，对数切点 `kAcesCctLogCut = 0.155251141552511`；
- 高于切点采用 $(\log_2(\text{lin}) + 9.72) / 17.52$，将场景线性光 `[-0.00692, 222.86]`（约 **18 档动态范围**）平滑压缩至 `[0, 1]`，使 `65³` 3D LUT 在暗部与高光均具备极高采样精度。

---

## 5. ACES 2.0 / OpenColorIO v2 与 `.cube` 3D LUT 管线

### 5.1 后端抽象与平台分层

`src/yacut/core/color_management.{hpp,cpp}` 定义了 `ColorManagementConfig` 与 `IColorManagementBackend` 接口，按平台编译期解耦：

| 维度 | 桌面端 `OcioColorBackend` (`YACUT_HAS_OCIO=1`) | 移动端 / 无 OCIO `BuiltinColorBackend` |
| --- | --- | --- |
| 实现文件 | `src/yacut/core/ocio_color_backend.{hpp,cpp}` | `src/yacut/core/color_management.cpp` |
| 外部依赖 | BSD-3 OpenColorIO v2（内置 ACES 2.0 配置） | 零外部依赖 |
| 配置加载 | 优先加载外部 `ocio_config_path`；否则由 `select_builtin_aces2_config_name()` 自动选取推荐版 `studio-config` + `aces-v2`（次选 `cg-config` + `aces-v2`） | 固定 `"builtin-bradford"`；若显式传入 `ocio_config_path` 则返回 `unsupported_format` |
| IDT（输入） | `bake_input_lut()`：将 OCIO `CPUProcessor` 烘焙为 `65³` 3D LUT（线性输入带 `acescct` Shaper，Log/非线性输入 `shaper = none`） | `bake_input_lut()` 返回 `nullptr`，由 GPU/CPU 解析 EOTF + Bradford 3×3 矩阵直通 |
| ODT（输出） | `bake_output_lut()`：基于 `resolve_display_view()` + 可选 `look_name`（`LegacyViewingPipeline`）+ 可选叠加 `creative_lut_cube_path` 烘焙 `65³` ACEScct 3D LUT | 仅当加载了 `creative_lut_cube_path` 时烘焙 `Bradford + OETF/BT.2390 + .cube` 的 `65³` ACEScct 3D LUT |
| CPU 直算 | `apply_input_cpu()` / `apply_output_cpu()`（`OCIO::PackedImageDesc` 向量化执行） | 标量解析 + `BakedColorLut3D::evaluate()` |

> **构建门禁与 ABI 防护**：根 `CMakeLists.txt` 提供 `YACUT_RELEASE_ASSERT_OCIO` 选项用于发布构建强制校验 OCIO 已启用；`src/yacut/core/CMakeLists.txt` 内置 MSVC ABI 门禁，防止 Windows MSVC 构建误链 MinGW/MSYS 来源的外部 OpenColorIO 包。

### 5.2 OCIO 色彩空间与 Display/View 自动解析

`ocio_color_backend.cpp` 内置多候选精确匹配 + 子串回退逻辑，兼容 ACES 2.0 Studio/CG 与主流外部 `.ocio` 配置：

- **源色彩空间（`resolve_source_colorspace()`）**：优先匹配电影机与 ACES Log 空间——`ACEScc`、`ACEScct`、`S-Log3 S-Gamut3.Cine`、`ARRI LogC3 (EI800)`、`ARRI LogC4`、`Apple Log Profile`、`CanonLog2 CinemaGamut D55`、`V-Log V-Gamut`、`D-Log D-Gamut`，其次匹配 `Linear`、`Rec.2100-PQ`、`Rec.2100-HLG`、`Display P3`、`sRGB` 与 `Rec.1886 Rec.709`。
- **目标 Display / View（`resolve_display_view()`）**：按目标 `hal::ColorInfo` 自动选择 `Rec.2100-PQ` / `Rec.2100-HLG` / `Display P3` / `sRGB` / `Rec.1886 Rec.709` Display，并在 `pick_best_view_for_display()` 中优先匹配 `ACES 2.0` 视图（HDR 优先 `1000 nits`，SDR 优先 `SDR`），次选 `ACES 1.0` 或配置默认视图。
- **缓存复用**：所有烘焙结果按 `in|src->dst|shaper` / `out|src->display/view|look=...` 键在后端内部互斥缓存，`OCIO::PackedImageDesc` 单次向量化烘焙 `65³`（274,625 格点）仅耗时数毫秒。

### 5.3 `BakedColorLut3D` 与 `.cube` 解析器

`src/yacut/core/cube_lut.{hpp,cpp}` 提供跨后端统一的 3D LUT 载体与标准 Adobe/Iridas `.cube` 解析器：

- **内存布局**：`RGBA float32` 一维数组，长度 `edge_size³ × 4`，**R 最快、G 次之、B 最慢**（索引 `((b * N + g) * N + r) * 4`），与 Vulkan/Metal 3D 纹理 `(u=R, v=G, w=B)` 坐标完全一致。
- **内容指纹**：`compute_hash()` 对 `edge_size`、`shaper`、`domain_min/max` 与全部 `rgba` 字节做 FNV-1a 64-bit 哈希，GPU 纹理缓存直接按 `hash` 命中复用，避免重复上传。
- **`.cube` 规范支持**：支持 `TITLE`、`LUT_3D_SIZE`（有效范围 `2..129`）、`DOMAIN_MIN`、`DOMAIN_MAX`；遇到 `LUT_1D_SIZE` 显式返回 `unsupported_format`；严格校验有限浮点与格点总数。
- **采样坐标公式**（对齐半纹素中心，消除边界偏移）：
  $$\text{uvw} = \frac{\text{clamp}(u, 0, 1) \cdot (N - 1) + 0.5}{N}$$

### 5.4 GPU / CPU 3D LUT 执行细节

| 后端 | 纹理格式与绑定槽位 | 缓存策略 | 覆盖阶段 |
| --- | --- | --- | --- |
| **Vulkan** | `sampler3D`：输入绑定 `set = 0, binding = 4`（PushConstants `flags` bit 13/14）；回读/导出 Compute 绑定 `binding = 1`；预览 SwapChain 绑定 `binding = 2`（`present.frag` 级联于 `binding = 1` Windows ICC `display_lut` 之前） | 按 `hash` 缓存（Compute LRU 上限 8 项，未启用时绑定 1³ 占位纹理） | 输入 `ColorNormalizeOp` + 回读/零拷贝硬编 Compute（`readback.comp`）+ 实时预览（`VulkanSwapchain`） |
| **Metal** | `texture3d<float>`：输入绑定 `texture(4)`；回读/导出 Compute 绑定 `texture(3)`；预览 `mf_present_fs` 绑定 `texture(1)` | 按 `(hash, edge_size)` 缓存（未启用时绑定 1³ 占位纹理） | 输入 `ColorNormalizeOp` + 回读/零拷贝硬编 Compute（`mf_readback_to_*` / `mf_export_to_*_tex`）+ 实时预览（`cocoa_metal_presenter.mm`） |
| **CPU** | 直接遍历 `BakedColorLut3D::rgba` 执行 `evaluate()` 精确三线性插值 | 直接持有 `std::shared_ptr<const BakedColorLut3D>` | 无 GPU 兜底（含 Per-Asset IDT 与 ODT）、单测对账 |

---

## 6. HDR 显示器直通预览与导出色彩标记

### 6.1 跨平台 HDR 显示策略 SSOT（`hdr_display_policy.hpp`）

`src/yacut/core/hdr_display_policy.hpp` 零图形 SDK 依赖，统一规范 Metal EDR 与 Vulkan SwapChain 的亮度与格式协商：

- **HDR 直通触发条件**（`frame_prefers_hdr_passthrough()`）：合成输出为 `rgba16f` 或 `rgb10a2`，且具备宽色域（`bt2020` / `display_p3`）、HDR 传递（`pq` / `hlg`）或高色深（`bit10` / `bit12`）之一。
- **Vulkan SwapChain 协商优先级**（`select_vulkan_swapchain_format()`，需启用 `VK_EXT_swapchain_colorspace`）：
  1. **`HdrDisplayMode::hdr10_pq`**：`VK_FORMAT_A2B10G10R10_UNORM_PACK32` + `VK_COLOR_SPACE_HDR10_ST2084_EXT`（绝对亮度 PQ，Windows / Linux 语义一致）；
  2. **`HdrDisplayMode::extended_linear`**：`VK_FORMAT_R16G16B16A16_SFLOAT` + `VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT`（scRGB 浮点线性直通）；
  3. **`HdrDisplayMode::sdr`**：平滑回落至 `B8G8R8A8_UNORM` / `R8G8B8A8_UNORM` + `VK_COLOR_SPACE_SRGB_NONLINEAR_KHR`。

### 6.2 macOS Metal EDR 零回读直通

实现位于 `src/yacut/platform/macos/cocoa_metal_presenter.mm` 与 `kMetalPresentShaderSource`（`src/yacut/platform/apple/metal_color_convert_shaders.hpp`）：

- **动态 EDR 检测**：查询当前窗口所在 `NSScreen` 的 `maximumExtendedDynamicRangeColorComponentValue` 与 `maximumPotentialExtendedDynamicRangeColorComponentValue`，当 `edr_headroom > 1.01F` 且帧满足 `frame_prefers_hdr_passthrough()` 时激活 EDR。
- **Layer 动态配置**：在 `CATransaction`（关闭隐式动画）中将 `CAMetalLayer` 切换为 `MTLPixelFormatRGBA16Float` + `wantsExtendedDynamicRangeContent = YES`，并按源工作空间原色匹配 `CGColorSpace`：
  - `bt2020` → `kCGColorSpaceExtendedLinearITUR_2020`
  - `display_p3` → `kCGColorSpaceExtendedLinearDisplayP3`
  - 其他 → `kCGColorSpaceExtendedLinearSRGB`
- **亮度直通**：macOS ExtendedLinear 空间以 `1.0 == SDR 参考白`，与引擎线性工作空间（`1.0 == 203 nits`）语义天然一致，Shader `dst_mode == 2` 直接直通 `> 1.0` 线性高光，不做裁剪、不做 8-bit 抖动。
- **SDR 回落**：非 HDR 显示器或关闭 EDR 时切回 `MTLPixelFormatBGRA8Unorm` + `kCGColorSpaceSRGB`，片元着色器自动执行色域 3×3 矩阵 + BT.2390 软滚降 + sRGB OETF + 零均值三角分布抖动（TPDF Dithering）。

### 6.3 Windows / Linux Vulkan HDR 直通与显示器校色

实现位于 `src/yacut/platform/vulkan/vulkan_swapchain.cpp`、`src/yacut/platform/vulkan/shaders/present.frag` 与 `src/yacut/platform/windows/win32_display_color.{hpp,cpp}`：

- **HDR10 PQ 直通（`dst_mode == 1`）**：
  - 线性工作空间经 3×3 矩阵转至 BT.2020 原色，乘以 `203.0` 得物理亮度（nits），经 `nits_to_pq()` + 10-bit TPDF 抖动（`1/1023`）写入 `A2B10G10R10_UNORM`；
  - 若驱动支持 `VK_EXT_hdr_metadata`，通过 `vkSetHdrMetadataEXT` 下发 BT.2020 原色、D65 白点、母版亮度（默认 `1000 / 0.005 nits`）与 MaxCLL/MaxFALL（默认 `1000 / 400 nits`，流级携带静态元数据时优先采用）；
  - **UI 叠层适配**：`is_overlay != 0` 的 sRGB BGRA8 叠层自动在 Shader 内转线性 BT.709 → BT.2020 → `203 nits` PQ，避免 HDR 模式下 UI 过暗或偏色。
- **scRGB 浮点直通（`dst_mode == 2`）**：
  - 线性工作空间转至 BT.709/sRGB 原色（**不截断负通道**，以负值无损表达 BT.2020 / Display P3 广色域）；
  - 按 Windows scRGB 规范（`1.0 == 80 nits`）乘以 `kScRgbLinearScaleFrom203Nits = 203.0 / 80.0 = 2.5375` 输出；UI 叠层同样经 sRGB EOTF 后乘以 `2.5375`。
- **Windows SDR 广色域显示器色彩管理（`win32_display_color.cpp`）**：
  1. **Win11 ACM / HDR 防二次压色**：通过 `QueryDisplayConfig` + `DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO` 检测 `advancedColorEnabled`；若 DWM 已接管色彩管理，则强制直通单位阵；
  2. **完整 ICC 3D LUT 烘焙**：通过 `GetICMProfileW` 读取显示器绑定的 ICC 文件，调用 Windows 原生 WCS/ICM（`CreateMultiProfileTransform` + `TranslateColors`，`INTENT_RELATIVE_COLORIMETRIC`）将 `sRGB → Display ICC`（含矩阵、TRC/Gamma 与校色表）烘焙为 **`33³` `RGBA16_UNORM` 3D LUT**，上传至 `present.frag` 的 `binding = 1`（`apply_gamut == 2`）；若与恒等变换偏差 `< 128/65535`（`< 0.2%`）则跳过；
  3. **DXGI EDID 兜底**：若无非 sRGB ICC，查询 `IDXGIOutput6::GetDesc1()` 获取显示器原生 CIE xy 三原色与白点，经 Bradford CAT 计算 3×3 矩阵并同步烘焙 `33³` 3D LUT。

### 6.4 HDR / SDR 导出色彩标记与编码通路对比

#### 容器与码流色彩标记（VUI + `colr` nclx + `mdcv`/`clli`）

- **编码器 VUI**：
  - FFmpeg 软/硬编（`soft_video_encoder.cpp` / `hw_video_encoder.cpp` / `video_encoder_common.cpp`）经 `color_mapping.hpp` 写入 `AVCodecContext` 与每帧 `AVFrame` 的 `color_primaries` / `color_trc` / `colorspace` / `color_range`；
  - Apple VideoToolbox（`videotoolbox_encoder.cpp` + `cv_color_utils.hpp`）同时配置 `VTSessionSetProperty(kVTCompressionPropertyKey_ColorPrimaries / TransferFunction / YCbCrMatrix)` 并通过 `attach_cv_color_info()` 向每个 `CVPixelBuffer` 附加 `ShouldPropagate` 色彩附件。
- **封装器 `colr` box 与 HDR 静态元数据（`src/yacut/ffmpeg/muxer.cpp`）**：
  - `configure_video()` 将 `parameters.color` 写入 `AVCodecParameters`（自动生成 MP4/MOV `colr` `nclx` 标签，如 SDR `1-1-1`、HDR10 PQ `9-16-9`、HLG `9-18-9`；当 `matrix == identity` 时按 `AVCOL_SPC_UNSPECIFIED` 写入避免把普通 YUV 误标为 RGB）；
  - `attach_hdr_static_metadata()` 在 `parameters.hdr_metadata` 有效时，按 **SMPTE ST 2086** 精度（色度坐标分母 `50000`，亮度分母 `10000`，原色取自 `color_math::primary_xy()` + D65 白点 `(15635/50000, 16450/50000)`）写入 `AV_PKT_DATA_MASTERING_DISPLAY_METADATA`（`mdcv`），并写入 `AV_PKT_DATA_CONTENT_LIGHT_LEVEL`（`clli`，MaxCLL / MaxFALL 钳位至 `[0, 10000]`）。

#### 导出像素回读与 ODT 执行通路对比

| 导出路径 | 触发条件 | ODT / 3D LUT 与 YUV 转换执行位置 | 性能特征 |
| --- | --- | --- | --- |
| **Apple 零拷贝直通** (`MetalGpuContext::export_platform_buffer`) | 同尺寸、非 `preserve_alpha`、编码器支持 `platform_buffer`（VideoToolbox，**含 ACES 2.0 / `.cube` `output_color_lut`**） | **Metal Compute**（`mf_export_to_nv12_tex` / `p010` / `p210`）在 GPU 完成 ODT 3D LUT + OETF/PQ/HLG + TPDF 抖动并直写 IOSurface `CVPixelBuffer`（支持 ProRes 10-bit 4:2:2 `p210`） | 零 CPU 像素拷贝，最高吞吐 |
| **Win/Linux 零拷贝直通** (`VulkanGpuContext::export_platform_buffer`) | 同尺寸、非 `preserve_alpha`、编码器支持 `platform_buffer`（`AV_PIX_FMT_D3D11` / `AV_PIX_FMT_VAAPI`，**含 ACES 2.0 / `.cube` `output_color_lut`**） | **Vulkan Compute**（`readback.comp` NV12/P010）在 GPU 完成 ODT 3D LUT + OETF/PQ/HLG + TPDF 抖动并直接拷贝至共享 D3D11 NT Handle / DMA-BUF 2-plane 纹理 | 零 CPU 像素拷贝，直通硬件编码器 |
| **GPU Compute 回读** (`MetalGpuContext::readback` / `VulkanGpuContext::readback`) | `preserve_alpha`、缩放重采样、软编或不支持 `platform_buffer` 的硬编 | **Metal / Vulkan Compute** 在 GPU 完成 3D LUT 硬件三线性采样 + OETF/PQ/HLG + TPDF 抖动 + RGB→YUV 紧凑打包，仅回读目标格式字节流 | 全 GPU 色彩计算；1080p ACES 2.0 65³ ODT LUT Vulkan 实测 **0.995 ms / 1,004.8 fps**，Metal 实测 **0.506 ms / 1,974 fps** |

> **关键细节**：`src/yacut/editor/exporter.cpp` 在初始化 `VideoCommitter` 时仅在 `!cfg_.preserve_alpha && cfg_.encoder.accepts_platform_buffer()` 下开启零拷贝直通，并将 `cfg_.output_color_lut` 直接透传给 `IGpuContext::export_platform_buffer()`，使 ACES 2.0 / `.cube` 导出与普通导出同样享受全链路零 CPU 拷贝硬编直通。

---

## 7. 已知缺口与演进路线

结合当前代码实现及 [workflow_and_export_presets.md](workflow_and_export_presets.md)、[specialty_devices_research.md](specialty_devices_research.md) 预研结论，明确以下待补齐能力与工程边界：

### 7.1 近期优先演进项

1. **Vulkan / Metal GPU Compute ODT LUT 与全桌面零拷贝硬编（`KI-01` / `KI-02` 已全部落地）**
   - **已落地**：Vulkan 回读已落地 `readback.comp`（U8 / NV12 / P010 三档）Compute Pass（1080p ACES 2.0 65³ ODT LUT 从 303.4 ms 降至 **0.995 ms / 1,004.8 fps**）；`IGpuContext::export_platform_buffer()`（Vulkan + Metal）均已支持直接透传 `output_color_lut`，`Exporter` `VideoCommitter` 已全面解除 `output_color_lut == nullptr` 限制，Windows（D3D11 NT Handle）、Linux（DMA-BUF）与 macOS（IOSurface `CVPixelBuffer`）在 ACES 2.0 / `.cube` 导出下均保持全链路零 CPU 拷贝硬编直通。

2. **素材级（Per-Asset）IDT `.cube` 3D LUT 与输入色彩覆盖（`KI-08` 已全部落地）**
   - **已落地**：草稿 L3 层支持在 `assets[id].idt` 声明 `{ "lut", "output_transfer", "output_primaries" }`（严格语义化，草稿层不耦合厂商 preset 名称），以及在 `assets[id].color_override` 声明纯元数据 `{ "primaries", "transfer", "matrix", "range" }`（用于修正缺失或错误容器色彩标签）；加载期由 `core::bake_idt_cube_lut()` 一次性将 `.cube` 输出与对应 EOTF + Bradford 3×3 色域矩阵融合烘焙为单个 `BakedColorLut3D`，保证 IDT 输出恒为当前线性工作空间，并经 `OpContext` 缓存同时注入 **GPU 与 CPU 兜底路径 `ColorNormalizeOp`**（仓库不打包任何厂商 `.cube` 文件）。

3. **实时预览 Presenter 接入 OCIO / Creative ODT 3D LUT（已全部落地）**
   - **已落地**：`hal::VideoSurface` 新增 `display_color_space()` 与 `set_output_color_lut()`；`YACutEditor::attach_surface()` 自动调用 `color_backend->bake_output_lut(working_primaries, surface.display_color_space())`，直通 GPU Surface 下发至 `VulkanSwapchain`（`present.frag` `binding = 2`，`ACEScct` Shaper + 65³ `sampler3D`，级联于 Windows ICC `display_lut` `binding = 1` 之前且仅作用于视频帧、不污染 UI 叠层）与 `cocoa_metal_presenter.mm`（`mf_present_fs` `texture(1)`）；非直通 CPU Surface 由 `ReadbackPresenterAdapter` 在回读阶段应用 `output_color_lut` 防止双重套用，实现预览与导出的所见即所得（WYSIWYG）。Windows 物理 HDR 显示器点亮回归验收归入 Milestone 5（`KI-05`）。

4. **移动端工作空间线性契约统一与精简色彩后端（对应 `KI-09`，归入 Milestone 5）**
   - **现状**：iOS / Android 默认 SDR 工程（`WorkingPrecision::auto_detect` + `bt709_sdr`/`display_p3`）当前走非线性 `BGRA8` 工作纹理（桌面端为 `RGBA16F` 线性光），会导致同一 `.yafx` / `EffectOp` / `CompositorOp` 在桌面与移动端看到的传递函数不一致；且移动端不引入 OpenColorIO v2，走 `BuiltinColorBackend`（仅支持标准 EOTF + Bradford CAT + 外部 `.cube`）；
   - **方向（接入移动端 Milestone 5 时一并落地）**：
     - **全端线性工作空间硬契约**：将移动端默认 SDR 工作纹理从普通 `BGRA8` 切换为硬件 sRGB 格式（Vulkan `VK_FORMAT_B8G8R8A8_SRGB` / Metal `MTLPixelFormatBGRA8Unorm_sRGB`），保持 4 B/px 零额外显存/带宽开销，由 GPU 硬件采样/写回自动完成 sRGB↔Linear 转换，使所有 `EffectOp` / `.yafx` / `CompositorOp` 在着色器内恒为线性光（HDR / ACEScg 仍自动走 `RGBA16F`）；
     - 涉及改动文件：`src/yacut/hal/media_info.hpp`（或纹理格式枚举）、`src/yacut/editor/ops/op_context.cpp` & `color_normalize_op.cpp`、`src/yacut/platform/vulkan/vulkan_{gpu_context,renderer,swapchain}.cpp`、`src/yacut/platform/apple/metal_{gpu_context,renderer}.mm`；
     - 在现有 `IColorManagementBackend` 契约下，于 `BuiltinColorBackend` 中按需补充轻量解析版相机 Log（如 Apple Log / S-Log3 / D-Log）与精简 ACES 2.0 ODT，无需改动上层编辑器与 GPU 渲染管线。

5. **跨层色彩一致性 Preflight 校验（已落地）**
   - **已落地**：`validate_preset_compatibility()` 已在 `src/yacut/editor/presets.{hpp,cpp}` 实现（详见 [workflow_and_export_presets.md](workflow_and_export_presets.md) 第 4.4 节），可在导出启动前检测 Editor 工作空间（如 `bt709_sdr` / `bit8`）与 HDR10/HLG 等导出配置之间的色彩错配并输出结构化诊断建议。

### 7.2 明确不做的工程边界

- **Dolby Vision Profile 5（专有 IPTPQc2）解码与 Dolby Vision 动态 RPU 编码**：受限于杜比专有协议与授权边界，明确不支持；Profile 5 继续保持快速拒绝报错，Profile 8.x 继续走兼容基底层直通。
- **广电正式母版封装（MXF / IMF / JPEG 2000）**：面向影视后期的定位为 **ACES 2.0 + ProRes 422 HQ / 4444 (MOV) 中间母版 + HDR10 (HEVC Main10 + `mdcv`/`clli`) 交付**。
