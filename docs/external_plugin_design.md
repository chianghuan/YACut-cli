# YACut.CLI 音视频外部算法插件接入设计（External Processor Plugins）

> **状态**：架构设计定稿（待实施）· 2026-12-22
>
> **相关文档**：[视频渲染图架构](render_plan_architecture.md) · [音视频管线](audio_video_pipeline.md) · [特效资源包 `.yafx`](effect_package_design.md) · [字幕与字体设计](subtitle_and_font_design.md)

---

## 一、设计动机与核心原则

作为跨平台 C++20 剪辑引擎 SDK，YACut 不适合在核心库内硬绑定特定 AI 推理框架（ONNX Runtime / PyTorch / TensorRT / CoreML / OpenCV）或商业/高危许可算法（人像抠像、AI 语音降噪、人声分离、美颜、超分、变声、混响/母带压缩等）。

同时，宿主 App 或第三方集成方往往已经拥有成熟的自研或平台原生算法（例如 macOS/iOS Apple Vision & CoreML、Windows DirectML/ONNX、Android NNAPI/MediaPipe、商业音频 DSP 库）。因此需要一条**一等公民级的外部插件通路**，满足以下 5 条核心原则：

1. **受引擎原生调度治理**：外部视频插件直接接入 `RenderPlan` DAG 与 `core::run_on()` 协程治理，外部音频插件直接接入 `AudioPipeline` 预渲染执行器，与解码、色彩归一化、`.yafx` GPU 特效、合成、编码形成无缝异步流水线，享有统一的 **背压（`TokenAdmission`）、三道取消门（`EpochSource` / `CancelView`）与 `EpochBarrier` 复位**。
2. **不侵入核心渲染拓扑**：不针对单一算法（如抠像、降噪）硬加专用 `RenderOp`；视频侧复用 `EffectOp` + `MaskApplyOp`，音频侧复用并扩展 `hal::IAudioEffect`。
3. **零色彩精度损失与低带宽桥接**：视频工作空间保持线性 `RGBA16F` 预乘 Alpha；AI 视觉插件通过能力协商获取低分辨率 `sRGB8` 输入、仅回传单通道 `R8` Alpha Matte，由引擎在原分辨率线性工作空间上完成高质量合成。
4. **音频延迟严格补偿**：音频插件必须上报真实处理延迟 `latency()`，由 `PlaybackClock` 与离线导出器统一补偿，保证高延迟 AI 降噪/人声分离不引发音画偏移。
5. **零重依赖与商业合规隔离**：核心 SDK 零 AI 框架依赖；宿主按需在进程内注册实现，商业闭源与开源分发边界清晰。

---

## 二、总体架构：音视频双通道统一插件模型

```mermaid
flowchart LR
  subgraph Host["宿主 App / 外部算法实现（SDK 零依赖）"]
    VP["VideoProcessorPlugin\n(如 MODNet/RVM 抠像 · Vision · 超分 · 跟踪)"]
    AP["AudioProcessorPlugin\n(如 RNNoise/AI 降噪 · 人声分离 · EQ/压缩)"]
  end

  REG["BackendRegistry\n(video_processor / audio_processor)\n随 YACutEditor::clone() 自动继承工厂"]
  VP -.->|register| REG
  AP -.->|register| REG

  subgraph VideoDAG["视频 RenderPlan 流水线（TokenAdmission + run_on）"]
    DEC["ClipDecodeOp / ImageLoadOp"] --> CN["ColorNormalizeOp\n(Linear RGBA16F)"]
    CN --> EFX["EffectOp\n(分流: .yafx GPU Shader 或 plugin:*)"]
    EFX -->|"形态 A: 原地透明帧"| COMP["CompositorOp"]
    EFX -->|"形态 B: R8 Matte"| MASK["MaskApplyOp"] --> COMP
  end

  subgraph AudioPipe["音频 AudioPipeline 流水线（audio_pool + PlaybackClock）"]
    ADEC["AudioTrackDecoder\n(+ TimeStretcher)"] --> A1["Clip AudioPlugin\n(降噪/人声分离)"]
    A1 --> A2["Track AudioPlugin\n(EQ/压缩/侧链闪避)"]
    A2 --> MIX["AudioMixer"] --> A3["Master AudioPlugin\n(母带限幅/混响)"]
    A3 --> ASINK["Realtime / Offline AudioSink\n(总延迟自动补偿)"]
  end

  REG -.-> EFX
  REG -.-> A1
  REG -.-> A2
  REG -.-> A3
```

### 统一草稿声明与 L1 热更（零新轨道语法）

复用既有三段式草稿契约，外部插件通过 `plugin:<name>` 逻辑标识引用，参数与 `bypass` 热更统一走 L1 `params.effects[id]`（与 `.yafx` 完全同源）：

```json
{
  "tracks": [
    {
      "id": "v-fg",
      "kind": "video",
      "clips": [
        {
          "id": "c-person",
          "type": "video",
          "asset": "interview",
          "layer": 2,
          "timeline": { "start": 0, "end": 5000 },
          "source": { "in": 0 },
          "effects": [
            { "id": "matte_1", "asset": "plugin:person_matting" },
            { "id": "glow_1", "asset": "fx_neon_fire" }
          ],
          "audio_effects": [
            { "id": "denoise_1", "asset": "plugin:ai_voice_denoise" }
          ]
        }
      ]
    }
  ],
  "params": {
    "effects": {
      "matte_1": {
        "bypass": false,
        "args": {
          "edge_feather": { "type": "f64", "value": 1.5 },
          "spill_suppress": { "type": "f64", "value": 0.4 }
        }
      },
      "denoise_1": {
        "bypass": false,
        "args": {
          "strength": { "type": "f64", "value": 0.85 }
        }
      }
    }
  }
}
```

---

## 三、视频外部插件通路（融入 `RenderPlan` 流水线）

### 3.1 注册与能力协商（编译期查询，热路径零查询）

在 `core::BackendKind` 中新增 `video_processor`，通过 `BackendRegistry` 注册工厂（`YACutEditor` 提供便捷转发 `register_video_processor(name, factory)`）。图编译期查询 `VideoPluginCapabilities`：

```cpp
enum class VideoPluginOutputKind : std::uint8_t {
  alpha_mask_r8 = 0,  // 推荐：仅产出单通道 R8 Alpha Matte，由引擎在原分线性工作空间合成
  full_rgba,          // 产出完整处理后帧（如超分、美颜、风格迁移）
  metadata_only,      // 仅产出结构化帧元数据（如跟踪点/人脸框，不改像素）
};

enum class VideoPluginInputFormat : std::uint8_t {
  cpu_bgra8 = 0,       // CPU 内存 BGRA8（默认，最易对接 ONNX/OpenCV）
  native_gpu_texture,  // 原生 GPU 纹理句柄（零拷贝对接 CoreML/DirectML/Vulkan）
};

enum class VideoPluginColorSpace : std::uint8_t {
  srgb8_straight = 0,  // SDR sRGB8（99% AI 视觉模型训练空间）
  working_linear,      // 引擎线性工作空间（RGBA16F / BGRA8 Premultiplied）
};

struct VideoPluginCapabilities {
  VideoPluginOutputKind output_kind = VideoPluginOutputKind::alpha_mask_r8;
  VideoPluginInputFormat input_format = VideoPluginInputFormat::cpu_bgra8;
  VideoPluginColorSpace input_color_space = VideoPluginColorSpace::srgb8_straight;
  std::uint32_t preferred_width = 0;   // 0 = 原尺寸；>0 时引擎在 GPU 侧低成本降采样后传入
  std::uint32_t preferred_height = 0;
  bool stateful_temporal = false;      // true = 有跨帧时序状态（如 RVM），要求串行+Seek复位
  bool run_on_gpu_executor = false;    // false = 调度到独立 plugin_pool，绝不阻塞渲染线程
};
```

### 3.2 运行期接口契约

每个 `(clip_id, instance_id)` 在 `OpContext` 内独立实例化并托管生命周期（`editor.clone()` 各自创建独立实例，绝不跨 Editor 共享有状态实例）：

```cpp
struct VideoPluginProcessContext {
  core::Timestamp timeline_ts{0};
  core::Timestamp local_ts{0};
  core::Timestamp source_ts{0};
  float progress = 0.0F;
  double duration_sec = 0.0;
  std::span<const core::NamedEvaluatedParam> args;
  core::CancelView cancel;  // 透传硬取消门，长推理可主动提前退出
};

class IVideoProcessorPlugin : public core::Backend {
 public:
  virtual VideoPluginCapabilities capabilities() const noexcept = 0;
  virtual core::Status configure(const VideoPluginConfig& cfg) = 0;
  // Seek / Epoch 切换 / 倒放跳变时由引擎自动调用，清空时序隐藏态（如 RVM r1..r4）。
  virtual void reset_state() noexcept {}
  virtual core::Status process(const VideoPluginProcessContext& ctx,
                               const VideoPluginFrameView& input,
                               VideoPluginFrameOutput& output) = 0;
};
```

### 3.3 流水线调度与与现有算子的协作

1. **两种管线形态**：
   - **原地 Filter（`EffectOp`）**：当 `EffectOp` 的 `asset` 为 `plugin:*` 时，由 `eval_effect` 调度插件执行；若 `output_kind == alpha_mask_r8`，引擎将返回的 `R8` Matte 上传 GPU 并与**原分辨率线性 `RGBA16F` 帧**相乘（可选边缘羽化与去溢色），产出标准预乘 Alpha 帧无缝交给下游 `.yafx`（如 `text_neon_fire.yafx` 沿人像轮廓发光）与 `CompositorOp`。
   - **跨轨遮罩（`MaskApplyOp`）**：当抠像结果需要复用在多条轨道（例如底层原视频 + 中间层文字 + 顶层人像抠像）时，`RenderPlan` 编排为单个插件节点输出 `R8` Matte 供 `MaskApplyOp` 消费，避免同一帧重复跑两次模型。
2. **“低分 sRGB 进 → R8 Mask 出 → 高分线性原图合”**：
   - 4K `RGBA16F` 视频只需在 GPU 侧降采样转出 `512p sRGB8` 给 AI 模型，回读带宽降低 **~30×**，且原画 10-bit / HDR / ACES 线性色彩完全不受损失。
3. **执行器亲和与流水线并发**：
   - **无状态插件（`stateful_temporal == false`）**：通过 `core::run_on(plugin_pool, token, ...)` 在独立插件线程池执行，可随 `TokenAdmission` 多帧并发流水线推进（第 $N$ 帧在渲染合成时，第 $N+1$ 帧已在跑模型、第 $N+2$ 帧已在解码）。
   - **有状态时序插件（`stateful_temporal == true`）**：按 `(clip_id, instance_id)` 绑定独立 `SerialExecutor` 保证严格帧序，且在 `EpochBarrier` 或源时间戳非连续跳变时自动调用 `reset_state()`。
4. **Matte 缓存（调色/改字零重复推理）**：
   - `OpContext` 维护按 `(asset_id, source_pts, plugin_id, params_hash)` 索引的 **`R8` Matte 有界 LRU 缓存**（720p 单张仅 ~0.9 MB）。暂停状态下调整文字、背景、调色或下游 `.yafx` 参数时 100% 命中缓存，零重复推理。

---

## 四、音频外部插件通路（融入 `AudioPipeline` 与 AV Sync）

### 4.1 三级挂载点（与视频管线对称）

| 挂载层级 | 草稿路径 | 管线位置 | 典型场景 |
| :--- | :--- | :--- | :--- |
| **Clip 级** | `tracks[].clips[].audio_effects[]` | `AudioTrackDecoder`（+ TimeStretcher）之后、`AudioMixer` 之前 | 单片段 AI 降噪、人声分离、单人变声、局部 EQ |
| **Track 级** | `tracks[].audio_effects[]` | 轨内片段拼合后、`AudioMixer` 混音前 | 整轨配音压缩器、去齿音、BGM 自动闪避（Sidechain） |
| **Master 级** | `params.master.audio_effects[]`（或顶层 `audio_effects[]`） | `AudioMixer` 混音后、最终限幅前 | 母带压缩/限幅、空间混响、全局风格化 |

### 4.2 接口契约（扩展现有 `hal::IAudioEffect`）

在保留 [audio_effect.hpp](../src/yacut/hal/audio_effect.hpp) 既有 `planar float32` 布局、`configure()`、`reset()`、`latency()` 约束的基础上，为外部音频插件定义 `IAudioProcessorPlugin`（注册至 `BackendKind::audio_processor`）：

```cpp
struct AudioPluginCapabilities {
  std::uint32_t preferred_block_frames = 0;  // 0 = 任意块长；>0（如 RNNoise 480 / STFT 512）由引擎自动 Reblock
  bool supports_sidechain = false;           // 是否接收第二路侧链音频（如人声触发 BGM 闪避）
  bool stateful_temporal = true;             // 绝大多数滤波/降噪/混响均为有状态，默认 true
};

struct AudioPluginProcessContext {
  core::Timestamp timeline_ts{0};
  core::Timestamp local_ts{0};
  std::uint32_t sample_rate = 48000;
  std::span<const core::NamedEvaluatedParam> args;  // 按 64-sample sub-block 同步求值
  std::span<const float> sidechain_planar;          // 可选侧链输入
  core::CancelView cancel;
};

class IAudioProcessorPlugin : public core::Backend {
 public:
  virtual AudioPluginCapabilities capabilities() const noexcept = 0;
  virtual core::Status configure(const hal::AudioEffectConfig& cfg) = 0;
  virtual core::Status process(const AudioPluginProcessContext& ctx,
                               std::span<float> planar_io,
                               std::size_t frames) = 0;
  // 离线导出片尾冲刷内部延迟线/残响尾音，确保尾帧不截断。
  virtual core::Status drain_tail(std::span<float> planar_out, std::size_t& out_frames) {
    out_frames = 0;
    return {};
  }
  // 必须准确上报算法延迟（含 Reblock 缓冲），供 AV Sync 提前调度与离线导出裁切。
  virtual std::chrono::nanoseconds latency() const noexcept = 0;
  virtual void reset() noexcept = 0;
};
```

### 4.3 调度、定长重分块与严格 AV Sync 延迟补偿

1. **实时回调零阻塞**：
   - 所有音频插件均在 `audio_pool` / `audio_track_executor` 预渲染线程上经 `core::run_on()` 执行，产出进入环形缓冲区供硬件回调无锁读取；**严禁**在 WASAPI / CoreAudio / ALSA 实时回调线程中执行任何外部插件代码。
2. **自动定长 Reblocker**：
   - 当 AI 音频模型（如 RNNoise 固定 480 样本 / 10ms、STFT 模型固定 512/1024 样本）声明了 `preferred_block_frames > 0` 时，由引擎封装统一的定长分块环形缓冲器，自动将其引入的额外分块延迟计入总 `latency()`。
3. **音画同步与离线导出精确对齐**：
   - **实时播放**：`AudioPipeline` 汇总整条链路（Clip + Track + Master）插件延迟 `total_effect_latency`，交由 `PlaybackClock` 按 `audio_schedule(T) = T - (device_latency + total_effect_latency)` 提前预渲染，即使 AI 降噪/人声分离引入 `40–100 ms` 延迟，口型与画面仍毫秒级对齐。
   - **离线导出**：片头自动丢弃 `total_effect_latency` 对应的 priming 静音样本，片尾调用 `drain_tail()` 补齐残响/尾音样本，保证导出成片总时长与相位精确无偏移。
4. **Seek / Epoch 复位**：
   - 经 `EpochBarrier` 发生 Seek、倒放或热更切换时，引擎自动清空 Reblocker 并调用每个插件的 `reset()`，避免前一段音频残响串音到新位置。

---

## 五、异常降级、生命周期与 ABI 边界

1. **可配置故障策略（`PluginFailurePolicy`）**：
   - **实时预览默认 `bypass_with_warning`**：未注册插件名或单帧推理超时/报错时自动透传原画面/原音频并上报诊断警告，不中断预览播放；
   - **离线导出默认 `fail_fast`**：插件缺失或推理失败立即返回明确错误码（`not_registered` / `execution_failed`），防止悄无声息导出“没抠像/没降噪”的残次成片（可按需显式覆写为允许降级）。
2. **实例隔离与销毁安全**：
   - `BackendRegistry` 仅保存无状态工厂闭包；每次 `VideoPipeline` / `AudioPipeline` 组装时创建独立实例并由 `OpContext` / `AudioTrackDecoder` 持有，销毁前严格等待所在执行器排空（与 `ClipSessionManager` / `EffectGpuCache` 同一安全拆除契约）。
3. **两阶段 ABI 演进**：
   - **Phase 1（C++20 进程内插件）**：宿主通过 `YACut::yacut` SDK 直接继承 `IVideoProcessorPlugin` / `IAudioProcessorPlugin` 注册，零序列化损耗、支持直接传递平台 GPU 纹理句柄；
   - **Phase 2（纯 C ABI 动态库插件，可选）**：在 C++ 接口外封装版本化纯 C 结构体表 `yacut_plugin_api_v1`，支持第三方以独立 `.dll`/`.so`/`.dylib` 分发并动态加载，隔离编译器与 C++ STL ABI 差异。

---

## 六、分阶段实施规划

- **Phase 1（视频外部插件 + `MaskApplyOp` 实装）**：
  - `BackendRegistry` 增加 `BackendKind::video_processor`；
  - `EffectOp` 支持 `plugin:*` 路由与“低分 sRGB 进 → `R8` Matte 出 → 高分线性原图合”桥接；
  - 实装 `MaskApplyOp` 单通道遮罩合成 + `OpContext` `R8` Matte LRU 缓存；
  - 提供内置纯 CPU 色度抠像（Chroma Key）示例插件作为端到端单测与参考实现。
- **Phase 2（音频外部插件 + 延迟补偿闭环）**：
  - `BackendRegistry` 增加 `BackendKind::audio_processor`；
  - 接入 Clip / Track / Master 三级 `audio_effects[]` 算子链、自动 Reblocker、实时 `PlaybackClock` 延迟补偿与离线导出 `drain_tail()` 精确对齐；
  - 提供内置噪声门/简单滤波示例插件完成端到端延迟对齐回归。
- **Phase 3（GPU 零拷贝插件与 C ABI 动态加载）**：
  - 开放 `native_gpu_texture` 零拷贝通道（Metal `MTLTexture` / `CVPixelBuffer`、Vulkan `VkImage`、D3D11/12 共享句柄）；
  - 提供可选 C ABI 动态库插件加载器与插件 SDK 头文件包。
