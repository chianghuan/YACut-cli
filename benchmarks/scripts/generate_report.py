#!/usr/bin/env python3
# Copyright (c) 2026 Jiang Huan. All rights reserved.
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial
"""Generate a standardized Markdown benchmark report from a YACut JSON snapshot.

Usage:
  python3 benchmarks/scripts/generate_report.py <snapshot.json> [--title "..."] [--output <report.md>]
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
from typing import Any


CATEGORY_ORDER = ("core", "ocio", "gpu", "lottie", "playback", "scrub", "grab", "export")
CATEGORY_LABELS = {
    "core": "核心算子 / 探测 / 加载",
    "ocio": "色彩管理 / OpenColorIO",
    "gpu": "GPU 1080p 色转 / 回读 / 3D LUT",
    "lottie": "Lottie 矢量渲染",
    "playback": "端到端播放（Playback）",
    "scrub": "端到端拖动预览（Scrub）",
    "grab": "端到端抽帧（Grabber）",
    "export": "端到端离线导出（Exporter）",
}


def fmt_opt(val: Any, fmt: str = ".1f", suffix: str = "") -> str:
    if val is None:
        return "—"
    return f"{float(val):{fmt}}{suffix}"


def render_report(data: dict[str, Any], snapshot_rel: str, title: str | None) -> str:
    env = data.get("environment", {})
    pm = data.get("process_memory", {})
    profile = data.get("profile") or f"{env.get('os', 'unknown')}-{env.get('arch', 'unknown')}"
    commit = data.get("git_commit", "unknown")
    ts = data.get("timestamp_utc", "")
    date_str = ts[:10] if len(ts) >= 10 else "unknown"

    lines: list[str] = []
    heading = title or f"YACut.CLI 性能基线报告（{date_str} · `{profile}`）"
    lines.append(f"# {heading}\n")

    lines.append("## 一、基线元信息\n")
    lines.append("| 字段 | 值 |")
    lines.append("| --- | --- |")
    lines.append(f"| **日期 / 时间 (UTC)** | `{ts}` |")
    lines.append(f"| **Git Commit** | `{commit}` |")
    lines.append(f"| **Profile** | `{profile}` |")
    lines.append(f"| **OS / 架构** | {env.get('os', '?')} `{env.get('arch', '?')}` |")
    lines.append(f"| **CPU / 内存** | {env.get('cpu', '?')} / {fmt_opt(env.get('total_ram_gb'), '.0f', ' GB')} |")
    lines.append(f"| **GPU** | {env.get('gpu') or '—'} |")
    lines.append(f"| **编译器 / 构建** | {env.get('compiler', '?')} (`{env.get('build_type', '?')}`) |")
    lines.append(f"| **启用后端** | `{env.get('backends', '?')}` |")
    lines.append(f"| **OpenColorIO** | `{'ON' if env.get('ocio_enabled') else 'OFF'}` |")
    lines.append(f"| **原始快照** | [`{snapshot_rel}`]({snapshot_rel}) |\n")

    if pm:
        lines.append("### 整进程内存水位总览\n")
        lines.append("| 指标 | 数值 | 说明 |")
        lines.append("| --- | ---: | --- |")
        lines.append(f"| **Process Peak RSS** | **{fmt_opt(pm.get('peak_rss_mb'), '.1f', ' MB')}** | 整进程历史峰值物理常驻内存 |")
        lines.append(f"| **End PSS / Footprint** | {fmt_opt(pm.get('end_pss_mb'), '.1f', ' MB')} | 结束态真实物理足迹（macOS `phys_footprint` / Linux `Pss` / Win `PrivateUsage`） |")
        lines.append(f"| **End RSS** | {fmt_opt(pm.get('end_rss_mb'), '.1f', ' MB')} | 结束态物理常驻内存 |")
        lines.append(f"| **End VSS** | {fmt_opt(pm.get('end_vss_mb'), '.1f', ' MB')} | 结束态虚拟地址空间 |")
        lines.append(f"| **End GPU Alloc** | {fmt_opt(pm.get('end_gpu_alloc_mb'), '.1f', ' MB')} | 结束态 GPU 分配量（验证纹理/缓冲池无泄漏） |\n")

    benches: list[dict[str, Any]] = data.get("benchmarks", [])

    # Section 2: Latency & Throughput
    lines.append("## 二、耗时与吞吐量基线（强判定指标）\n")
    lines.append("| 分类 | Benchmark | Iters | Median (ms) | Mean (ms) | P95 (ms) | Min (ms) | 吞吐量 |")
    lines.append("| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |")

    def cat_rank(b: dict[str, Any]) -> tuple[int, str]:
        c = b.get("category", "")
        return (CATEGORY_ORDER.index(c) if c in CATEGORY_ORDER else 99, b.get("name", ""))

    ordered = sorted(benches, key=cat_rank)
    for b in ordered:
        cat = b.get("category", "")
        tp = f"{float(b['throughput']):,.1f} {b.get('unit', '')}".strip()
        lines.append(
            f"| {cat} | `{b['name']}` | {b['iterations']} | "
            f"**{float(b['median_ms']):.3f}** | {float(b['mean_ms']):.3f} | "
            f"{float(b['p95_ms']):.3f} | {float(b['min_ms']):.3f} | {tp} |"
        )
    lines.append("")

    # Section 3: Memory Watermarks
    mem_rows = [b for b in ordered if "memory" in b]
    if mem_rows:
        lines.append("## 三、分项内存水位基线（VSS / RSS / PSS-Footprint / GPU）\n")
        lines.append("| Benchmark | PSS Peak (MB) | PSS After (MB) | PSS Delta (MB) | RSS Peak (MB) | VSS Peak (MB) | GPU Peak (MB) |")
        lines.append("| --- | ---: | ---: | ---: | ---: | ---: | ---: |")
        for b in mem_rows:
            m = b["memory"]
            delta = float(m.get("pss_delta_mb", 0.0))
            delta_s = f"{delta:+.1f}"
            lines.append(
                f"| `{b['name']}` | **{fmt_opt(m.get('pss_peak_mb'))}** | "
                f"{fmt_opt(m.get('pss_after_mb'))} | {delta_s} | "
                f"{fmt_opt(m.get('rss_peak_mb'))} | {fmt_opt(m.get('vss_peak_mb'))} | "
                f"{fmt_opt(m.get('gpu_peak_mb'))} |"
            )
        lines.append("")

    # Section 4: Playback / Scrub Telemetry
    pb_rows = [b for b in ordered if "playback" in b]
    if pb_rows:
        lines.append("## 四、播放与 Scrub 呈现遥测（信息性参考指标，非跨机强红线）\n")
        lines.append("| Benchmark | Presented / Expected | Dropped | Janks (>1.5×) | Severe Janks (>3.0×) | Max Gap (ms) | Pres FPS |")
        lines.append("| --- | ---: | ---: | ---: | ---: | ---: | ---: |")
        for b in pb_rows:
            p = b["playback"]
            lines.append(
                f"| `{b['name']}` | {p['presented_frames']} / {p['expected_frames']} | "
                f"{p['dropped_frames']} | {p['jank_count']} | {p['severe_jank_count']} | "
                f"{float(p['max_frame_gap_ms']):.2f} | {float(p['presented_fps']):.1f} |"
            )
        lines.append("")
        lines.append("> 注：`e2e_scrub_coalesce_burst_720p_gpu` 的 `Expected=60` 代表高频拖动事件输入总数，引擎按设计合并冗余中间落点，因此 `Presented < 60` 且 `Dropped = 0` 属预期行为。\n")

    # Section 5: Reproduction
    lines.append("## 五、复现与后续回归对比命令\n")
    lines.append("```bash")
    lines.append("cmake -S . -B build/bench -G Ninja -DCMAKE_BUILD_TYPE=Release \\")
    lines.append("  -DYACUT_BUILD_TESTS=OFF -DYACUT_BUILD_BENCHMARKS=ON")
    lines.append("cmake --build build/bench --target yacut_benchmark -j")
    lines.append("")
    lines.append(f"./build/bench/benchmarks/yacut_benchmark --json --profile={profile} \\")
    lines.append(f"  > benchmarks/history/$(date +%Y-%m-%d)_$(git rev-parse --short HEAD)_{profile}.json")
    lines.append("")
    lines.append("python3 benchmarks/scripts/compare_bench.py \\")
    lines.append(f"  benchmarks/baselines/{profile}.json \\")
    lines.append(f"  benchmarks/history/$(date +%Y-%m-%d)_$(git rev-parse --short HEAD)_{profile}.json")
    lines.append("```")
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate Markdown report from benchmark JSON.")
    parser.add_argument("snapshot", type=Path, help="Input benchmark JSON file")
    parser.add_argument("--title", default=None, help="Optional report title")
    parser.add_argument("--snapshot-link", default=None, help="Relative markdown link to snapshot")
    parser.add_argument("--output", type=Path, default=None, help="Output Markdown path (stdout if omitted)")
    args = parser.parse_args()

    with args.snapshot.open("r", encoding="utf-8") as f:
        data = json.load(f)

    rel_link = args.snapshot_link or f"../history/{args.snapshot.name}"
    md = render_report(data, rel_link, args.title)
    if args.output is not None:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(md, encoding="utf-8")
    else:
        print(md)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
