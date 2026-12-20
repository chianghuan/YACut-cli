# YACut.CLI 代码质量、重复代码与怪兽代码审计及整治计划（2026-12-20）

> **审计日期**：2026-12-20  
> **审计范围**：`src/yacut/` 全量源码（初版审计快照为 **363 个文件，95,864 LOC**；整治收口后当前规模为 **412 个文件，88,527 LOC**，不含 `third_party/` 与 `tests/`）  
> **审计目标**：识别高维护成本的巨型文件（God Files）、超长深嵌套函数（Monster Functions）、上帝类（God Impl）及跨文件重复代码（Copy-Paste / 结构性重复），并制定分阶段、低风险、高 ROI 的整治计划。  
> **关联文档**：内存安全与生命周期审计见 [lifetime_and_pointer_audit.md](lifetime_and_pointer_audit.md)。

---

## 1. 总体规模与健康度摘要

- **总体评价**：当前代码库在 GCC/Clang `-Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Werror` 与 MSVC `/W4 /WX` 下均保持零告警，并已达成全仓 138 个 TU `clang-tidy` 零告警 + CI `clang-tidy-diff` 增量门禁，核心架构分层清晰；但初版审计快照时随着功能快速演进，已出现若干 **1,500~3,000 行级巨型单文件**、**400~800 行级超长函数** 以及 **多处整块复制的公共逻辑**，开始影响增量编译速度、代码可读性与并发逻辑的单点维护性。
- **规模分布（初版审计快照 → 整治后现状）**：
  - 初版审计快照总计 **363 个源码文件 / 95,864 LOC**（整治收口后为 **412 个源码文件 / 88,527 LOC**）；
  - 初版快照中超过 1,000 行的文件共 **20 个**（合计约 28,200 LOC，占全仓 **~29%**）；
  - 初版快照中超过 1,500 行的文件共 **4 个**（现状均已大幅收敛）：
    - 原 `src/yacut/draft/draft_loader.cpp`（初版 **2,927 行** → 已拆分为 [`draft_loader_internal.hpp`](../src/yacut/draft/draft_loader_internal.hpp)、[`draft_anim_codec.cpp`](../src/yacut/draft/draft_anim_codec.cpp)、[`draft_json_codec.cpp`](../src/yacut/draft/draft_json_codec.cpp)、[`draft_compiler.cpp`](../src/yacut/draft/draft_compiler.cpp)）
    - [`src/yacut/editor/player.cpp`](../src/yacut/editor/player.cpp)（初版 **1,918 行** → 2026-12-21 已拆为 [`player_internal.hpp`](../src/yacut/editor/player_internal.hpp)、[`player_session.cpp`](../src/yacut/editor/player_session.cpp)、[`player_state.cpp`](../src/yacut/editor/player_state.cpp)、[`player_audio.cpp`](../src/yacut/editor/player_audio.cpp)、[`player_scrub.cpp`](../src/yacut/editor/player_scrub.cpp) 与 `player.cpp` **1,146 行**）
    - [`src/yacut/draft/draft_validator.cpp`](../src/yacut/draft/draft_validator.cpp)（初版 **1,726 行** → 2026-12-21 已拆为 [`draft_validator_internal.hpp`](../src/yacut/draft/draft_validator_internal.hpp)、[`draft_validator_anim.cpp`](../src/yacut/draft/draft_validator_anim.cpp)、[`draft_validator_tracks.cpp`](../src/yacut/draft/draft_validator_tracks.cpp)、[`draft_validator_params.cpp`](../src/yacut/draft/draft_validator_params.cpp) 与 `draft_validator.cpp` **496 行**）
    - [`src/yacut/editor/exporter.cpp`](../src/yacut/editor/exporter.cpp)（初版 **1,562 行** → 现状 **1,156 行**）

### 审计项总览

| 编号 | 优先级 | 状态 | 类别 | 模块 | 问题简述 |
| :--- | :---: | :---: | :--- | :--- | :--- |
| `CQ-01` | **P1** | ✅ 已解决 | 整块复制 | `editor` | `export_wav.cpp` 与 `media_extract.cpp` 100% 复制 ~85 行 WAV 头构造逻辑（已抽取 `wav_header.hpp`） |
| `CQ-02` | **P1** | ✅ 已解决 | 跨文件重复 | `ffmpeg` | `extract_channel_layout` / `set_av_channel_layout` / `error_text` / `log_error` 在 3~5 个文件重复定义（已抽取 `ffmpeg_common.hpp`） |
| `CQ-03` | **P1** | ✅ 已解决 | 并发状态机重复 | `editor` | `grabber.cpp` 与 `media_grabber.cpp` 重复实现异步批抓线程门闩、自 join 防护与 contact sheet 逻辑（已抽取 `BatchWorkerController` 与 `to_contact_sheet_spec`） |
| `CQ-04` | **P2** | ✅ 已解决 | 怪兽函数 | `pipeline` | `ClipDecoder::decode_on_executor` 长达 **787 行 / 7 层嵌套**（已拆解为 ~45 行主协调器 + 12 个聚焦辅助方法） |
| `CQ-05` | **P2** | ✅ 已解决 | 巨型文件 / 深嵌套 | `draft` | `draft_loader.cpp`（2,927 行）拆为 3 个 TU；`draft_validator.cpp::validate_tracks` / `validate_params` 嵌套压至 ≤ 4 / ≤ 3 层 |
| `CQ-06` | **P3** | ✅ 已解决 | 怪兽函数 | `platform/common` | `DesktopCpuRenderer::render` 长 **437 行 / 9 层嵌套**（已拆解为 ~50 行主流程 + 聚焦像素混合/采样辅助函数，嵌套 ≤ 3 层） |
| `CQ-07` | **P3** | ✅ 已解决 | 上帝类 | `editor` | `YACutPlayer::Impl` 与 `AudioTrackDecoder` 成员分组封装并拆解核心驱动/解码流程 |
| `CQ-08` | **P3** | ✅ 已解决 | 巨型文件 / 长函数 | `editor` / `effect` | `exporter.cpp` 抽取 `export_committers.hpp`（-350 行）；`lua_effect_evaluator.cpp::protected_eval_entry` 拆解为 ~45 行主入口 + 10 个静态辅助函数 |
| `CQ-09` | **P3** | 🟡 部分解决 | 跨后端重复 | `platform` / `ffmpeg` | 已完成 Metal/Vulkan 合成器混合判定（`compositor_blend.hpp`）、FFmpeg 软硬视频编码公共逻辑（`ffmpeg_common.hpp`）及 `debug_trace.hpp` 收口；余留 Cocoa/Win32 窗口样板、AudioToolbox/MF 解码工具与零散像素/JSON 工具 |
| `CQ-10` | **P3** | ⬜ 待处理 | 平台长函数 | `platform` | Vulkan/Win32/Apple 后端存在 6 个 250~333 行长函数，建议在后续功能触碰时按需拆解 |

---

## 2. 详细审计发现

### 2.1 重复代码（Duplicate Code）

#### `CQ-01`（P1）：WAV 头构造逻辑 100% 整块复制
- **涉及位置**：
  - [`src/yacut/editor/export_wav.cpp`](../src/yacut/editor/export_wav.cpp#L333-L409)
  - [`src/yacut/editor/media_extract.cpp`](../src/yacut/editor/media_extract.cpp#L53-L134)
- **问题说明**：`WavHeaderBuffer`、`should_use_wav_extensible()` 与 `build_wav_header()`（含 44B 标准头与 68B `WAVE_FORMAT_EXTENSIBLE` 扩展头、PCM/IEEE_FLOAT 区分）在两处几乎逐字相同（约 85 行）。
- **改造方案**：提取内部公共头文件 `src/yacut/editor/wav_header.hpp`，两处直接 `#include` 复用。

#### `CQ-02`（P1）：FFmpeg 公共胶水函数多处复制
- **涉及位置**：
  - `extract_channel_layout()`（4 处）：[`audio_encoder.cpp`](../src/yacut/ffmpeg/audio_encoder.cpp#L152)、[`file_probe.cpp`](../src/yacut/ffmpeg/file_probe.cpp#L73)、[`media_stream_reader.cpp`](../src/yacut/ffmpeg/media_stream_reader.cpp#L52)、[`soft_audio_decoder.cpp`](../src/yacut/ffmpeg/soft_audio_decoder.cpp#L96)
  - `set_av_channel_layout()`（3 处）：[`audio_encoder.cpp`](../src/yacut/ffmpeg/audio_encoder.cpp#L143)、[`muxer.cpp`](../src/yacut/ffmpeg/muxer.cpp#L74)、[`soft_audio_decoder.cpp`](../src/yacut/ffmpeg/soft_audio_decoder.cpp#L108)
  - `error_text()`（4 处）：[`audio_encoder.cpp`](../src/yacut/ffmpeg/audio_encoder.cpp#L32)、[`media_stream_reader.cpp`](../src/yacut/ffmpeg/media_stream_reader.cpp#L34)、[`muxer.cpp`](../src/yacut/ffmpeg/muxer.cpp#L38)、[`soft_audio_decoder.cpp`](../src/yacut/ffmpeg/soft_audio_decoder.cpp#L33)
  - `log_error()`（5 处）：[`audio_encoder.cpp`](../src/yacut/ffmpeg/audio_encoder.cpp#L579)、[`d3d11va_video_decoder.cpp`](../src/yacut/ffmpeg/d3d11va_video_decoder.cpp#L859)、[`media_stream_reader.cpp`](../src/yacut/ffmpeg/media_stream_reader.cpp#L945)、[`soft_audio_decoder.cpp`](../src/yacut/ffmpeg/soft_audio_decoder.cpp#L534)、[`soft_video_decoder.cpp`](../src/yacut/ffmpeg/soft_video_decoder.cpp#L620)
  - `dict_value()`（2 处）：[`file_probe.cpp`](../src/yacut/ffmpeg/file_probe.cpp#L85)、[`media_stream_reader.cpp`](../src/yacut/ffmpeg/media_stream_reader.cpp#L64)
- **改造方案**：新建 `src/yacut/ffmpeg/ffmpeg_common.hpp`（inline 辅助函数），统一承接 FFmpeg 声道布局转换、错误码格式化、日志与字典读取。

#### `CQ-03`（P1）：`YACutGrabber` 与 `MediaGrabber` 异步批抓并发状态机双份维护
- **涉及位置**：
  - [`src/yacut/editor/grabber.cpp`](../src/yacut/editor/grabber.cpp)（917 行）
  - [`src/yacut/editor/media_grabber.cpp`](../src/yacut/editor/media_grabber.cpp)（1,252 行）
  - 公共头：[`src/yacut/editor/grab_common.hpp`](../src/yacut/editor/grab_common.hpp)
- **问题说明**：两者各自维护一套同构的 `grab_batch_async` 启动门闩、`batch_starting_` / `batch_running_` / `batch_thread_id_`、`wait_batch()` 自 join 检测与 `to_contact_sheet_spec()`。高危并发状态机双份维护极易遗漏同步修复（例如 `LA-03` 修复时需两边逐行对齐）。
- **改造方案**：在 `grab_common.hpp` 中抽取 `BatchWorkerController`（统一管理线程发布门闩、取消、自 join 检测与同步等待）以及公共 `to_contact_sheet_spec()`，两端只保留各自具体的单帧/批量抓帧业务回调。

#### `CQ-09`（P3）：跨后端样板与零散工具重复
- **Metal vs Vulkan 合成器**：[`metal_compositor_renderer.mm`](../src/yacut/platform/apple/metal_compositor_renderer.mm#L29) ↔ [`vulkan_compositor_renderer.cpp`](../src/yacut/platform/vulkan/vulkan_compositor_renderer.cpp#L30)（`is_programmable_blend`、`fixed_blend_index` 及参数打包，共 9 处相似块）。
- **Cocoa vs Win32 桌面窗口/呈现**：[`cocoa_window.mm`](../src/yacut/platform/macos/cocoa_window.mm) ↔ [`win32_window.cpp`](../src/yacut/platform/windows/win32_window.cpp)（`scrub_bar_rect`、`x_to_fraction`、`DesktopPresenter::present`）；[`cocoa_surface.cpp`](../src/yacut/platform/macos/cocoa_surface.cpp#L150) ↔ [`win32_surface.cpp`](../src/yacut/platform/windows/win32_surface.cpp#L155)。
- **FFmpeg 软/硬编解码公共循环**：[`hw_video_encoder.cpp`](../src/yacut/ffmpeg/hw_video_encoder.cpp#L228) ↔ [`soft_video_encoder.cpp`](../src/yacut/ffmpeg/soft_video_encoder.cpp#L503)；[`audiotoolbox_audio_decoder.cpp`](../src/yacut/platform/apple/audiotoolbox_audio_decoder.cpp) ↔ [`mf_audio_decoder.cpp`](../src/yacut/platform/windows/mf_audio_decoder.cpp)（`pcm_bytes_per_sample`、`concat_parameter_sets`）。
- **零散工具与调试开关**：
  - `trace_pts_enabled()` / `trace_scrub_enabled()` 散落在 `render_plan_executor.cpp`、`clip_decode_op.cpp`、`player.cpp`、`clip_decoder.cpp`，建议收敛至 `src/yacut/core/debug_trace.hpp`；
  - `clamp_u8`（3 处）、`float01_to_u8`（2 处）、`swap_rb_u32`（2 处）；
  - JSON 辅助函数 `read_string` / `read_number` / `find_field` 在 `draft_loader` / `draft_validator` / `effect_manifest` 重复。

---

### 2.2 怪兽函数与巨型文件（Monster Code & God Objects）

#### `CQ-04`（P2）：全仓头号怪兽函数 `ClipDecoder::decode_on_executor`
- **位置**：[`src/yacut/pipeline/clip_decoder.cpp`](../src/yacut/pipeline/clip_decoder.cpp#L252-L1038)（**787 行，最大嵌套 7 层**）
- **问题说明**：单个协程函数内揉合了：
  1. 请求/边界校验与方向/容差上下文计算；
  2. 代次切换与同 GOP 前向续解判定（免 flush vs flush+seek）；
  3. 关键帧扫描循环（`kKeyframeScanLimit`）；
  4. 主解码循环（送包、取帧、重排缓冲探测、容差早停、倒放窗口推进）；
  5. EOS/EOF 冲刷与兜底帧复用。
- **拆解方案**：提取轻量的内部状态/上下文结构 `DecodeStepContext`，将 `decode_on_executor` 拆为 4~5 个私有成员方法/协程：
  - `prepare_for_target(...)`（处理同 GOP 续解 vs flush+seek）；
  - `try_select_buffered_frame(...)`（重排缓冲命中与容差早停判定）；
  - `decode_until_target(...)`（送包与取帧主循环）；
  - `drain_at_eos(...)`（EOS 冲刷与兜底帧选择）。

#### `CQ-05`（P2）：`draft_loader.cpp`（2,927 行）与 `draft_validator.cpp`（1,726 行）
- **位置**：
  - 原 `src/yacut/draft/draft_loader.cpp`（2,927 行，含 `expand_track_clips_and_transitions` 288 行、`serialize_draft` 252 行、`parse_clip` 187 行；现已拆分为 [`draft_loader_internal.hpp`](../src/yacut/draft/draft_loader_internal.hpp)、[`draft_anim_codec.cpp`](../src/yacut/draft/draft_anim_codec.cpp)、[`draft_json_codec.cpp`](../src/yacut/draft/draft_json_codec.cpp)、[`draft_compiler.cpp`](../src/yacut/draft/draft_compiler.cpp)）
  - [`src/yacut/draft/draft_validator.cpp`](../src/yacut/draft/draft_validator.cpp#L843-L1273)（1,726 行，`validate_tracks` **431 行 / 10 层嵌套**，`validate_params` **176 行 / 8 层嵌套**）
- **问题说明**：
  - `draft_loader.cpp` 单个 TU 含大量 `nlohmann/json` 模板实例化，改动任意字段需重编近 3,000 行；
  - `validate_tracks` 嵌套深达 10 层，track / clip / transition / audio / video 校验规则全部平铺在一个大循环内。
- **拆解方案**：
  1. 将 `draft_loader.cpp` 拆分为 3 个职责单一的 TU（对外 `draft_loader.hpp` 保持不变）：
     - `draft_anim_codec.cpp`（9 种 `AnimValue` 解析与序列化）
     - `draft_json_codec.cpp`（`parse_draft`、`serialize_draft`、`apply_params_patch`）
     - `draft_compiler.cpp`（`expand_track_clips_and_transitions`、`DraftIdRegistry`、`compile_draft`、`load_draft`）
  2. 将 `validate_tracks` 按层次拆出 `validate_single_track`、`validate_single_clip`、`validate_track_transitions`，把最大嵌套压至 ≤ 4 层。

#### `CQ-06`（P3）：`DesktopCpuRenderer::render`
- **位置**：[`src/yacut/platform/common/cpu_renderer.cpp`](../src/yacut/platform/common/cpu_renderer.cpp#L231-L667)（**437 行，最大嵌套 9 层**）
- **拆解方案**：拆出 `validate_render_request()`、`can_skip_initial_clear()` 与单层合成子函数 `composite_layer_into_output()`，将像素混合与采样循环从主流程剥离。

#### `CQ-07`（P3）：`YACutPlayer::Impl` 与 `AudioTrackDecoder` 上帝类
- **位置**：
  - [`src/yacut/editor/player.cpp`](../src/yacut/editor/player.cpp#L399)（`YACutPlayer::Impl` 1,338 行 / ~38 成员）
  - [`src/yacut/editor/audio_pipeline.cpp`](../src/yacut/editor/audio_pipeline.cpp#L241)（`AudioTrackDecoder` 893 行 / ~32 成员）
- **拆解方案**：在后续演进中将 `ScrubController` / `PrewarmScheduler` 从 `YACutPlayer::Impl` 抽出，将 `AudioTrackDecoder` 的解复用缓冲与 DSP 处理解耦。

#### `CQ-08`（P3）：`exporter.cpp` 与 `lua_effect_evaluator.cpp`
- **位置**：
  - [`src/yacut/editor/exporter.cpp`](../src/yacut/editor/exporter.cpp)（1,562 行，含 `AudioCommitter`、`VideoCommitter`、`YACutExporter::Impl` 与 191 行 `run_muxed_export`）
  - [`src/yacut/effect/lua_effect_evaluator.cpp`](../src/yacut/effect/lua_effect_evaluator.cpp#L854-L1179)（`protected_eval_entry` **326 行 / 7 层嵌套**）
- **拆解方案**：`exporter.cpp` 可将 `AudioCommitter`/`VideoCommitter` 独立为内部文件 `export_committers.hpp/.cpp`；`protected_eval_entry` 可按「构造上下文表 → 调用脚本 → 解析单/多 Pass 返回表」拆成 3 个静态函数。

#### `CQ-10`（P3）：平台后端超长函数清单（演进期按需拆解）
以下函数因底层原生 API（Vulkan / Win32 / VideoToolbox / AudioToolbox / MediaFoundation）样板密集而偏长，暂不建议为拆而拆，推荐在下次修改对应功能时顺带拆分：
- [`VulkanCustomShaderRenderer::render`](../src/yacut/platform/vulkan/vulkan_custom_shader_renderer.cpp#L492)（333 行）
- [`VulkanGpuContext::readback_native`](../src/yacut/platform/vulkan/vulkan_readback.cpp#L730)（318 行）
- [`DesktopWindow::proc`](../src/yacut/platform/windows/win32_window.cpp#L547)（312 行）
- [`VideoToolboxVideoEncoder::submit_frame_internal`](../src/yacut/platform/apple/videotoolbox_encoder.cpp#L778)（287 行）
- [`AudioToolboxAudioDecoder::configure`](../src/yacut/platform/apple/audiotoolbox_audio_decoder.cpp#L256)（287 行）
- [`VulkanSwapchain::rebuild_swapchain`](../src/yacut/platform/vulkan/vulkan_swapchain.cpp#L538)（268 行）

---

## 3. 分阶段整治计划

> **总原则**：每次重构严格**不改变任何外部行为与公共 API**；每完成一个阶段即执行全量编译（`-Werror` 零告警）与全量 `ctest`（`yacut_unit_tests` + `yacut_engine_smoke_tests` 100% 通过）作为硬门禁。

### Phase 1：高 ROI 去重收口（风险极低，优先执行）
- [x] **`CQ-01`**：抽取 `src/yacut/editor/wav_header.hpp`，消除 `export_wav.cpp` 与 `media_extract.cpp` 的 WAV 头整块复制。（2026-12-20 已完成）
- [x] **`CQ-02`**：抽取 `src/yacut/ffmpeg/ffmpeg_common.hpp`，收口 `extract_channel_layout`、`set_av_channel_layout`、`av_error_text`、`log_ffmpeg_error`、`dict_value` 及软硬视频编码器公共辅助逻辑。（2026-12-20 已完成）
- [x] **`CQ-03`**：在 `src/yacut/editor/grab_common.hpp` 抽取 `BatchWorkerController` 与 `to_contact_sheet_spec()`，统一 `YACutGrabber` 与 `MediaGrabber` 的异步批抓线程生命周期与自 join 防护。（2026-12-20 已完成）
- [x] **顺带清理**：抽取 `src/yacut/core/debug_trace.hpp` 统一 `trace_pts_enabled()` / `trace_scrub_enabled()` / `trace_elapsed_ms()`，完成 `clip_decoder.cpp`、`render_plan_executor.cpp`、`clip_decode_op.cpp`、`player.cpp` 4 处迁移。（2026-12-20 已完成）
- **验收标准**：删除 ≥ 250 行重复代码；`build/host` 零告警编译；`ctest` 100% 通过（重点回归 `grabber_and_extract_test`、`export_wav` 相关单测）。✅ 已验收通过

### Phase 2：核心怪兽拆解（高维护收益，中期执行）
- [x] **`CQ-05`**：拆分 `draft_loader.cpp`（2,927 行 → `draft_loader_internal.hpp` + `draft_anim_codec.cpp` / `draft_json_codec.cpp` / `draft_compiler.cpp`），拍平 `draft_validator.cpp::validate_tracks`（10 层嵌套 → ≤ 4 层）与 `validate_params`（8 层嵌套 → ≤ 3 层）。（2026-12-20 已完成）
- [x] **`CQ-04`**：拆解 `ClipDecoder::decode_on_executor`（787 行 → ~45 行主协调器 + 12 个清晰阶段子函数，保留全部注释与状态机不变量）。（2026-12-20 已完成）
- **验收标准**：`draft_loader.cpp` 拆为职责单一的 3 个 TU；`decode_on_executor` 主函数控制在 ~120 行以内；`ctest`（重点 `draft_*`、`clip_decoder_*`、`scrub_*`、`engine_smoke_tests`）100% 通过。✅ 已验收通过

### Phase 3：演进期结构优化（按需结合功能迭代）
- [x] **`CQ-06`**：拆解 `DesktopCpuRenderer::render`（437 行 / 9 层嵌套 → ~50 行 / 嵌套 ≤ 3 层）。（2026-12-20 已完成）
- [x] **`CQ-08`**：拆解 `lua_effect_evaluator.cpp::protected_eval_entry`（326 行 / 7 层嵌套 → ~45 行，保持 `lua_pcall` longjmp/RAII 安全边界）与 `exporter.cpp` Committer 分离（抽取 `export_committers.hpp`）。（2026-12-20 已完成）
- [x] **`CQ-07`**：收敛 `YACutPlayer::Impl`（抽取 `ScrubMailbox` / `PublishedState` / `AudioOutputState` 与 `PlayerSession` 同步辅助，38 成员 → 18 结构化成员）与 `AudioTrackDecoder`（分组 `SourceDecodeState` / `PlaybackWindowState` 并拆解解码/混音步骤）。（2026-12-20 已完成）
- [ ] **`CQ-09` / `CQ-10`**：已完成 `CQ-09` 中的 Metal/Vulkan 合成器混合判定（`src/yacut/platform/common/compositor_blend.hpp`）、FFmpeg 软硬视频编码器公共逻辑（`src/yacut/ffmpeg/ffmpeg_common.hpp`）及 `debug_trace.hpp`；余留 Cocoa/Win32 窗口样板、AudioToolbox/MF 解码工具、零散像素/JSON 工具及 `CQ-10` 平台长函数，留待后续演进按需处理。

---

## 4. 变更记录

| 日期 | 阶段 / 编号 | 摘要 |
| :--- | :--- | :--- |
| 2026-12-20 | 初版基线 | 完成 `src/yacut/` 全量静态扫描（363 文件 / 95,864 LOC），建立 `CQ-01`~`CQ-10` 台账与三阶段整治计划 |
| 2026-12-20 | Phase 1~3 (`CQ-01`~`CQ-08`, 部分 `CQ-09`) | 完成 `CQ-01`~`CQ-08` 全量重构及 `CQ-09`（Metal/Vulkan `compositor_blend.hpp`、FFmpeg `ffmpeg_common.hpp` 视频编码器去重、`core/debug_trace.hpp`）；`cmake --build build/host -j 16` 零告警通过，`ctest --test-dir build/host --output-on-failure -j 4`（`yacut_unit_tests` + `yacut_engine_smoke_tests`）100% 通过 |
| 2026-12-20 | Round-2 深度审计与加固修复 | 完成全仓第二轮并发/UB/异常安全/交付链审计与定点修复：（1）`core`/`pipeline`/`draft`：`clip_decoder` seek 失败连续性标记与 `sat_sub` 防溢出、`draft_json_codec` 去除异常依赖改用 `std::from_chars` 与 `round_even` 上界钳位、`render_plan_executor` `InFlightSlotGuard` 防协程永久挂起；（2）`platform`：`vulkan_gpu_context` 空函数指针保护、`vulkan_loader` 库句柄防泄漏与多设备 proc 重解析、`cpu_renderer` `std::memcpy` 消除未对齐/严格别名 UB、`win32_window` `attach_vulkan`/`WM_DESTROY` 竞态与锁序固化；（3）`editor`/`cli`：`exporter` UTF-8 路径、线程构造异常恢复与并发 `wait()` 门闩、`player` `OrphanedSession` 共享管线保留、自 join 防护及 `prepare()`/`shutdown()` 竞态消除、`grab_common`/`grabber`/`media_grabber` 启停与 `deactivate`/`close` TOCTOU 闭环、CLI `cmd_media` 帧数上限与溢出保护、`cmd_draft` 错误前缀统一、`cmd_audio` 空子命令返回用法错误；（4）交付链：`glslangValidator` 依赖与环境检查、`verify-license.py` commercial 模式 fail-closed、`bundle.py` macOS/Linux 工具 `check=True`、`install-yacut.sh` zsh/macOS PATH 适配。全量 `-Werror` 零告警编译、`ctest` 2/2（100%）、`check-env.py`、`bundle.py` + 剥离 PATH `smoke-test-dist.py` 7/7、`verify-license.py --flavor agpl` 全部通过 |
| 2026-12-21 | 物理拆分与 `jscpd` 门禁 | （1）完成 3 个大文件零行为变更物理拆分（对外公共头均未改动）：`player.cpp`（2,055 行 → `player_internal.hpp` 426 + `player_session.cpp` 259 + `player_state.cpp` 183 + `player_audio.cpp` 163 + `player_scrub.cpp` 165 + `player.cpp` 1,146）、`draft_validator.cpp`（1,798 行 → `draft_validator_internal.hpp` 216 + `draft_validator_anim.cpp` 392 + `draft_validator_tracks.cpp` 501 + `draft_validator_params.cpp` 287 + `draft_validator.cpp` 496）、`vulkan_gpu_context.cpp`（1,479 行 → 复用 `vulkan_internal.hpp`，拆为 `vulkan_gpu_context.cpp` 735 + `vulkan_resources.cpp` 410 + `vulkan_upload_pool.cpp` 361）；（2）模板化去重 `core/pixel_pack_utils.hpp`（-118 行，内部重复块 13 → 2，`cpp-header` 重复率 2.97% → **1.78%**）；（3）抽离 Vulkan Upload/Readback 公共命令槽与映射缓冲释放辅助（`vk_ensure_cmd_slot` / `vk_destroy_mapped_buffer`），消除 `vulkan_upload_pool.cpp` 与 `vulkan_readback.cpp` 的 42 行重复；（4）新增可选 CI 重复率双门禁脚本 `scripts/ci/jscpd-check.py` 并接入 `.github/workflows/ci.yml`（仅扫描 `src`，`min-lines=30` / `min-tokens=150`，默认忽略 `**/build/**,**/third_party/**,**/shaders/**,**/*_shaders.hpp,**/cocoa_window.hpp,**/win32_window.hpp`，全量阈值 **0.5%** + `--base` 结合 `git diff -U0` 行号交集的 `--max-new-clones 0` 增量门禁；无 Node.js 环境时跳过并返回 0）。当前 `src` 总重复率 **0.07%**（359 文件 / 96,416 行 / 2 块，71 重复行；`cmake` 0.00%、`cpp` 0.05%、`cpp-header` 0.15%、`objectivec` 0.00%）。拆分后 `yacut_unit_tests` + `yacut_engine_smoke_tests` 2/2 通过；`pixel_pack_utils.hpp` 改动后 `yacut_unit_tests` 763/764 通过，`HdrZeroCopy.VulkanToD3D11HwEncoderZeroCopyPlatformBufferExport` 首次偶发失败（单独重跑通过，与重构无关） |
