# 输出素材封面导出设计与平台交付规范

> **状态**：设计中（尚未实现，底座 `YACutGrabber` 与 `IImageEncoder` 已就绪）  
> **关联模块**：`yacut::editor`、`yacut::hal`、`yacut::ffmpeg`、`apps/yacut_cli`  
> **关联文档**：[export.md](export.md)、[workflow_and_export_presets.md](workflow_and_export_presets.md)、[roadmap.md](roadmap.md)

---

## 1. 背景与目标

在面向多平台分发（YouTube、B站、抖音/TikTok、小红书、微信视频号、Instagram Reels 及播客平台）与 AI Agent 自动化成片场景中，**封面（Cover / Thumbnail）**与主音视频文件同等重要。

当前 YACut 已具备离线导出（`YACutExporter`）、时间线抽帧与缩放（`YACutGrabber`）、多格式图片编码（`IImageEncoder`：JPEG / PNG / WebP / BMP / YUV420P）以及 17 档平台 Export Preset，但尚未将封面作为导出链路的标准化产物纳入统一管理。

本文档明确两件事：
1. 沉淀主流音视频/播客平台对封面的**技术格式、多端裁切安全区与内容审核规范**；
2. 给出基于 YACut 现有底座的**封面导出架构设计**（外置封面图 + 容器内嵌封面 + HDR→SDR 色彩闭环 + 体积上限自适应压缩 + CLI/Preset 协同）。

---

## 2. 封面的三种交付形态与容器支持矩阵

封面输出在工程上应按**交付形态**解耦，允许按需组合（例如同时产出外置 JPG 供平台上传 + 内嵌进 MP4/M4A 供本地缩略图显示）：

| 交付形态 | 技术机制 | 适用场景 | 工程定位 |
| --- | --- | --- | --- |
| **① 外置独立封面图（Sidecar）** | 导出主文件的同时，在同目录输出独立图片（如 `out.cover.jpg`），按目标平台尺寸、比例与体积上限编码并 `.part` 原子落盘 | **绝对主力**。YouTube、B站、小红书、微信视频号、抖音开放平台等发布接口均单独上传封面文件 | **默认推荐形态** |
| **② 容器内嵌封面（Attached Pic）** | 将已编码的 JPEG/PNG 单帧作为附件写入音视频容器元数据（见下表） | 本地文件管理器缩略图（Windows Explorer / macOS Finder）、播客/音乐播放器专辑封面、本地媒体库 | **可选增强形态**（纯音频播客强需求） |
| **③ 首帧即封面（First-Frame）** | 在时间线 `00:00` 注入 1 帧或极短时长的精修封面画面 | 仅用于**无独立封面上传接口**的极简短视频分发链路 | 内容层策略（循环播放易闪屏，不替代外置封面） |

### 2.1 各容器内嵌封面支持矩阵

| 容器格式 | 是否支持内嵌封面 | FFmpeg / 容器层实现机制 | 备注 |
| --- | :---: | --- | --- |
| **MP4 / M4A** | ✅ | `AVStream` 设为 `AV_DISPOSITION_ATTACHED_PIC`，编码 `MJPEG`（JPEG）或 `PNG`，写入 ISO BMFF `udta/meta/ilst/covr` atom | 兼容 Apple/Windows 缩略图与播客播放器 |
| **MOV** | 🟡 部分 | 同上（`covr`） | QuickTime/Finder 支持良好，但部分第三方工具兼容性弱于 MP4 |
| **MP3** | ✅ | `AV_DISPOSITION_ATTACHED_PIC`，写入 ID3v2 `APIC` 帧 | 播客/音频分发标准 |
| **MKV** | ✅ | `AVMEDIA_TYPE_ATTACHMENT` 附件流（`filename="cover.jpg"` / `"cover.png"`，`mimetype="image/jpeg"` / `"image/png"`） | Matroska 标准附件机制 |
| **WebM** | ❌ | 标准不支持内嵌封面 | Preflight 告警并跳过内嵌，仅出外置封面 |
| **WAV** | ❌ | 标准 RIFF/WAV 无通用内嵌封面约定 | Preflight 告警并跳过内嵌，仅出外置封面 |

---

## 3. 封面画面来源与后处理闭环

### 3.1 三种画面来源

1. **时间线指定时刻抽帧（`timeline_pts`）**：指定草稿时间线时间戳 `pts`，复用离屏渲染管线出图，与成片所见即所得（保留调色、LUT、转场与烧录字幕）。
2. **智能自动选帧（`auto_best_frame`）**：在时间线关键帧或均匀时间点批量抽帧，过滤纯黑/纯色/过暗帧，结合清晰度评分（如拉普拉斯方差避免运动模糊）、对比度/主体区域自动挑选候选帧。
3. **外部设计图 / 独立封面合成（`external_file`）**：导入用户或 AI 生成的海报图，经 `IImageDecoder` 解码后按目标平台宽高与 `FillMode` 裁剪/适配；亦支持为 9:16 竖屏成片额外生成 3:4 或 16:9 封面。

### 3.2 必须守住的 4 个工程细节

1. **强制 HDR → SDR（sRGB 8-bit）色彩闭环**：
   - 当工程处于 `WorkingColorSpace::bt2020_hdr` / `aces_cg` 或导出 HDR10/HLG 成片时，封面图**必须**经 ODT / ITU-R BT.2390 Tone Mapping 转换为 **sRGB 8-bit（无 Alpha）**。
   - 禁止直接截取 PQ/HLG 原始帧编码为无 ICC 标记的 JPEG，否则在网页与移动端普遍出现灰蒙或高光过曝。
2. **文件体积上限自适应压缩（`max_bytes`）**：
   - 主流平台普遍存在 2 MB / 5 MB 上传红线，1080p/4K PNG 极易超限。
   - 默认优先编码为 JPEG；若首次编码体积超出 `max_bytes`（例如 YouTube 2 MB），按质量区间（如 `92 → 85 → 75 → 65`）二分下调 `jpeg_quality` 直至满足体积约束。
3. **像素方向归正（剥离 EXIF Orientation）**：
   - 外部导入图片若携带 EXIF 旋转标签，须在编码输出前将像素旋转归正并移除方向依赖，防止部分平台上传服务忽略 EXIF 导致封面横竖颠倒。
4. **原子落盘与失败隔离**：
   - 外置封面图与主视频同样采用同目录 `.part` 临时文件写入再原子重命名；主导出取消或失败时同步清理残留临时封面文件。

---

## 4. 主流平台封面技术格式与内容规范

### 4.1 平台技术规格与安全区矩阵

| 平台 / 场景 | 推荐比例与分辨率 | 支持格式 | 体积上限 | 核心裁切与安全区坑点 |
| --- | --- | --- | --- | --- |
| **YouTube（横屏）** | **16:9**，推荐 `1280×720` 或 `1920×1080`（最小宽 `640px`） | JPG / PNG / 静态 GIF | **≤ 2 MB** | **右下角**会被视频时长角标遮挡，切勿放关键文字 |
| **YouTube Shorts** | **9:16**，`1080×1920` | JPG / PNG（移动端多为视频选帧） | **≤ 2 MB** | 频道页与推荐流存在 9:16 与 16:9 居中裁切场景 |
| **B站（Bilibili）** | 横屏 **16:9**（`1920×1080` / `1280×720`，历史兼容 `1146×717` 16:10，最小 `960×600`）；竖屏 **3:4 / 9:16** | JPG / PNG（推荐 JPG） | **≤ 5 MB**（部分活动/旧接口 ≤ 2 MB） | 动态流和部分推荐卡片会裁为 **4:3**，文字应留在居中 4:3 安全区；右下角有播放量/时长遮挡 |
| **抖音 / TikTok** | 竖屏 **9:16**（`1080×1920`）或 **3:4**（`1080×1440`）；横屏 **16:9**（`1920×1080`） | JPG / PNG | **≤ 5 MB**（开放平台 API 常限 2–5 MB） | **个人主页网格按 3:4 居中裁切**，9:16 封面的标题与主体必须落在中部 3:4 安全区 |
| **小红书** | 首推 **3:4**（`1242×1660` 或 `1080×1440`，信息流占屏面积最大）；也支持 1:1、16:9（短边 ≥ `600px`） | JPG / PNG / WebP（推荐 JPG/PNG） | ≤ 20 MB（建议压至 1–3 MB） | 强首图点击率导向；带其他平台水印极易被限流 |
| **微信视频号** | 竖屏 **9:16** / **3:4** / **6:7**（`1080×1260`）；横屏 **16:9**（`1920×1080`） | JPG / PNG | **≤ 5 MB** | **多端裁切最复杂**：朋友圈/聊天转发卡片裁为 **6:7 或 1:1**，核心主体与文字必须锁定在居中 **6:7（甚至 1:1）** 区域 |
| **Instagram Reels** | **9:16**，`1080×1920`（最小 `420×654`） | JPG / PNG | **≤ 8 MB** | 个人主页网格居中裁为 **3:4（或 1:1）**，上下边缘易被裁掉 |
| **播客 / 音频平台**<br>（Apple Podcasts / Spotify / 小宇宙） | **严格 1:1**，`1400×1400` ~ `3000×3000`（推荐 `3000×3000`），72 dpi | JPG / PNG（**无透明通道**，sRGB） | Apple 建议 ≤ 500 KB（托管平台通常 ≤ 2–5 MB） | 建议同时输出外置图 + 内嵌至 M4A(`covr`) / MP3(`APIC`) |

> [!TIP]
> **全平台通用工程基线**：若未针对单一平台定制，默认输出 **sRGB 8-bit、无 Alpha、方向归正的 JPEG，体积压至 ≤ 2 MB**，即可同时满足绝大多数视频平台的硬性校验。

### 4.2 平台内容审核与视觉规范

1. **合规与防限流红线**：
   - **去水印**：严禁包含其他平台 Logo/ID 水印（如抖音/快手/剪映角标），小红书、视频号、B站均会直接限流或打回。
   - **禁站外导流**：封面上不能出现二维码、微信号、手机号或站外链接。
   - **图文一致**：禁止与正文无关的标题党/虚假画面，YouTube 与国内主流平台均会做封面与视频内容一致性抽检。
   - **安全内容**：无低俗擦边、血腥暴力、医疗/金融绝对化承诺用语。
2. **构图与可读性建议**：
   - **安全区意识**：竖屏封面核心主体与文字放**居中 6:7 / 3:4 安全区**；横屏封面避开**右下角时长角标**和**左右边缘（4:3 安全区）**。
   - **高对比与精简文字**：移动端缩略图尺寸小，标题建议控制在 8–12 字以内，配合高对比描边或底色块。
   - **画面干净**：避开黑帧、转场过渡半透明帧、高速运动模糊帧与无意义黑边。

---

## 5. YACut 架构落地设计

### 5.1 复用现有底座

- **抽帧与重采样**：直接复用 [`YACutGrabber`](../src/yacut/editor/grabber.hpp)（`grab_frame` / `GrabOptions` / `core::FillMode`）。
- **图片编码与原子写盘**：直接复用 [`IImageEncoder`](../src/yacut/hal/image_encoder.hpp)（`encode_to_memory` 供内嵌封面与体积探测，`encode_to_file` 供外置封面 `.part` 原子落盘）。
- **一致性预检**：复用 [`validate_preset_compatibility()`](../src/yacut/editor/presets.hpp)，在导出启动前拦截不支持内嵌封面的容器（WebM/WAV）、非法路径或超限规格。

### 5.2 建议新增的接口契约

1. **导出配置面（[`exporter.hpp`](../src/yacut/editor/exporter.hpp)）**：参考 `ExportSubtitleOptions` 增加正交配置 `ExportCoverOptions`：

```cpp
enum class CoverExportMode : std::uint8_t {
  none = 0,      // 默认：不生成封面
  sidecar,       // 仅输出外置封面图（同目录 <stem>.cover.<ext> 或显式路径）
  embedded,      // 仅写入容器内嵌封面（MP4/M4A/MOV/MP3/MKV）
  both,          // 同时输出外置封面图与容器内嵌封面
};

enum class CoverSourceKind : std::uint8_t {
  timeline_pts = 0,   // 从时间线指定时刻抽帧（默认 0ns 或显式 pts）
  auto_best_frame,    // 关键帧/均匀采样自动择优（避黑帧与运动模糊）
  external_file,      // 导入外部设计图（经 IImageDecoder + 方向归正 + FillMode 裁剪）
};

struct ExportCoverOptions {
  CoverExportMode mode = CoverExportMode::none;
  CoverSourceKind source = CoverSourceKind::timeline_pts;
  std::chrono::nanoseconds pts{0};
  std::string external_image_path;  // source == external_file 时有效
  std::string sidecar_path;         // 为空时自动推导为 <output_stem>.cover.<ext>

  std::uint32_t width = 0;          // 0 表示沿用导出视频尺寸（或 Preset 默认封面尺寸）
  std::uint32_t height = 0;
  core::FillMode fill_mode = core::FillMode::aspect_fill;

  hal::ImageEncodeFormat format = hal::ImageEncodeFormat::jpeg;
  int jpeg_quality = 90;
  std::uint64_t max_bytes = 2U * 1024U * 1024U;  // 0 表示不限制体积；>0 时自动降质量压缩
};
```

2. **封装层（[`hal/muxer.hpp`](../src/yacut/hal/muxer.hpp) 与 [`ffmpeg/muxer.hpp`](../src/yacut/ffmpeg/muxer.hpp)）**：
   - 在 `hal::MuxOptions` 中增加可选 `CoverImagePayload`（`std::vector<std::uint8_t> encoded_bytes` + `hal::ImageEncodeFormat format`）。
   - `ffmpeg::Muxer::open()` / `write_header()` 按容器类型注册 `AV_DISPOSITION_ATTACHED_PIC` 流（MP4/M4A/MOV/MP3）或 `AVMEDIA_TYPE_ATTACHMENT` 流（MKV），并在 `write_header()` 后提交单帧附件包；WebM/WAV 跳过。
3. **Preset 与 CLI 协同**：
   - 在 `ExportPreset`（[`presets.hpp`](../src/yacut/editor/presets.hpp)）中为各平台预设附带默认封面规格建议（如 `youtube_*` → 16:9 `1280×720` ≤ 2 MB，`tiktok_1080p_vertical` → 9:16 `1080×1920` ≤ 5 MB，`audio_podcast_m4a` → 1:1 `3000×3000` + `both`）。
   - `yacut export` 扩展 CLI 参数：`--cover-mode none|sidecar|embedded|both`、`--cover-at <ms>`、`--cover-file <path>`、`--cover-size <WxH>`、`--cover-max-bytes <n>`；`--json` 结果事件中返回 `cover_sidecar_path`、`cover_embedded`、`cover_bytes` 供 AI Agent 下游发布链直接消费。

### 5.3 建议实施阶段

- **Phase 1（外置封面闭环）**：落地 `ExportCoverOptions`（`sidecar` + `timeline_pts` / `external_file`）、HDR→SDR 强转、体积上限二分压缩与 `yacut export` 参数。
- **Phase 2（容器内嵌与 Preset 联动）**：打通 `MuxOptions` 的 MP4/M4A/MOV/MP3 `attached_pic` 与 MKV Attachment 写入，接入 `validate_preset_compatibility()` 预检与平台默认封面规格。
- **Phase 3（智能选帧与安全区自检）**：落地 `auto_best_frame`（黑帧过滤 + 清晰度评分），并在 `inspect-video` / `export` 中提供可选安全区网格叠加预览供 AI Agent 视觉验收。
