# YACut.CLI 性能基线与版本演进总表

> **维护规则**：本文件按硬件 Profile 分表记录各版本核心指标，**只追加新行、不覆盖历史**。基线切换时在“备注”列注明 `Baseline Promoted`。

---

## Profile 1: `macos-arm64-m1max-metal`（Apple M1 Max / 64 GB / Metal + VideoToolbox + AudioToolbox / Release `-O3`）

- **当前官方基线**：[`baselines/macos-arm64-m1max-metal.json`](../baselines/macos-arm64-m1max-metal.json)（v1, 2026-12-17）

| 日期 | 版本 / Commit | 1080p NV12→F16<br>(ms) | 1080p F16→NV12<br>Readback (ms) | 1080p ODT 65³ LUT<br>Readback (ms) | Play TTFF<br>(ms) | Play 2s 掉帧/卡顿 | Scrub 快拖 12 步<br>(ms) | Scrub Peak GPU<br>(MB) | Grab 30f<br>(ms) | Export 720p 3s<br>(ms) | Peak RSS / End GPU<br>(MB) | 详细快照 / 报告 |
| --- | --- | ---: | ---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: | --- |
| 2026-12-17 | `v1-baseline` (`25a5ada`) | 0.303 | 0.402 | 0.504 | 32.67 | 0 / 0 (61/60f) | 34.68 | 386.4 | 65.20 | 461.70 | 125.7 / 0.7 | [JSON](../history/2026-12-17_v1-baseline_macos-arm64-m1max-metal.json) · [macOS 基线报告](2026-12-17_baseline_macos-arm64-m1max-metal.md) · [双端汇总](2026-12-17_v1-baseline-vulkan-metal.md) *(Baseline)* |
| 2026-12-17 | `p0-cvcache-flush` (`e438b27`) | 0.297 | 0.398 | 0.531 | 30.64 | 0 / 0 (61/60f) | 36.52 | **30.4** (-92.1%) | 68.85 | 460.60 | 125.7 / 0.7 | [JSON](../history/2026-12-17_p0-cvcache-flush_macos-arm64-m1max-metal.json) *(Metal CVMetalTextureCache 10ms age + 周期 Flush)* |

---

## Profile 2: `win-x64-rtx3060ti-vulkan`（Windows 11 / RTX 3060 Ti / Vulkan + D3D11VA + OCIO 2.5.2 / Release `-O3`）

- **当前官方基线**：[`baselines/win-x64-rtx3060ti-vulkan.json`](../baselines/win-x64-rtx3060ti-vulkan.json)（v1, 2026-12-17）

| 日期 | 版本 / Commit | 1080p NV12→F16<br>(ms) | 1080p F16→NV12<br>Readback (ms) | 1080p ODT 65³ LUT<br>Readback (ms) | Play TTFF<br>(ms) | Play 2s 掉帧/卡顿 | Scrub 快拖 12 步<br>(ms) | Grab 30f<br>(ms) | Export 720p 3s<br>(ms) | Peak RSS<br>(MB) | 详细快照 / 报告 |
| --- | --- | ---: | ---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | --- |
| 2026-12-17 | `v1-baseline` (`10cc2bb`) | 0.118 | 5.897 | 303.410 | — | — | — | 311.10 | 997.40 | — | [JSON](../history/2026-12-17_v1-baseline_win-x64-rtx3060ti-vulkan.json) · [v1 报告](2026-12-17_v1-baseline-vulkan-metal.md) *(Baseline; 待 Windows 补跑播放/Scrub/内存)* |
