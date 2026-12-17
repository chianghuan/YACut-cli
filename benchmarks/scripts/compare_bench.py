#!/usr/bin/env python3
# Copyright (c) 2026 Jiang Huan. All rights reserved.
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-YACut-Commercial
"""Compare two YACut benchmark JSON snapshots (baseline vs candidate).

Usage:
  python3 benchmarks/scripts/compare_bench.py <baseline.json> <candidate.json> [--markdown]

Exit codes:
  0: PASS or WARN only
  1: One or more benchmarks hit FAIL threshold
  2: Invalid input / missing file
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any


def load_json(path: Path) -> dict[str, Any]:
    with path.open("r", encoding="utf-8") as f:
        return json.load(f)


def pct_delta(base: float, cand: float) -> float:
    if base <= 0.0:
        return 0.0
    return (cand - base) / base * 100.0


def classify_timing(name: str, category: str, b: dict[str, Any], c: dict[str, Any]) -> tuple[str, str]:
    b_med = float(b["median_ms"])
    c_med = float(c["median_ms"])
    b_min = float(b.get("min_ms", b_med))
    c_min = float(c.get("min_ms", c_med))
    diff_ms = c_med - b_med
    diff_pct = pct_delta(b_med, c_med)
    min_pct = pct_delta(b_min, c_min)
    min_diff_ms = c_min - b_min

    # 1) 端到端链路（播放 / Scrub / 抽帧 / 导出）
    if category in ("playback", "scrub", "grab", "export") or name.startswith("e2e_"):
        if diff_pct > 10.0 and diff_ms > 1.0:
            return "FAIL", f"+{diff_pct:.1f}% (+{diff_ms:.2f}ms)"
        if diff_pct > 5.0 and diff_ms > 0.5:
            return "WARN", f"+{diff_pct:.1f}% (+{diff_ms:.2f}ms)"
        return "PASS", f"{diff_pct:+.1f}%"

    # 2) 毫秒级算子 / Readback / I/O (baseline >= 1.0 ms)
    if b_med >= 1.0:
        if diff_pct > 15.0 and diff_ms > 0.20:
            return "FAIL", f"+{diff_pct:.1f}% (+{diff_ms:.3f}ms)"
        if diff_pct > 8.0 and diff_ms > 0.10:
            return "WARN", f"+{diff_pct:.1f}% (+{diff_ms:.3f}ms)"
        return "PASS", f"{diff_pct:+.1f}%"

    # 3) 亚毫秒微基准 / 单 Pass GPU (< 1.0 ms)：相对 + 绝对双门槛，避免变频噪声误报
    if (diff_pct > 30.0 and diff_ms > 0.10) or (min_pct > 30.0 and min_diff_ms > 0.08):
        return "FAIL", f"+{diff_pct:.1f}% (+{diff_ms:.3f}ms)"
    if (diff_pct > 15.0 and diff_ms > 0.05) or (min_pct > 15.0 and min_diff_ms > 0.03):
        return "WARN", f"+{diff_pct:.1f}% (+{diff_ms:.3f}ms)"
    return "PASS", f"{diff_pct:+.1f}%"


def classify_memory(b_mem: dict[str, Any], c_mem: dict[str, Any]) -> tuple[str, str]:
    b_pss = float(b_mem.get("pss_peak_mb", 0.0))
    c_pss = float(c_mem.get("pss_peak_mb", 0.0))
    if b_pss <= 0.0 or c_pss <= 0.0:
        return "INFO", "-"
    diff_mb = c_pss - b_pss
    diff_pct = pct_delta(b_pss, c_pss)
    if diff_pct > 30.0 and diff_mb > 50.0:
        return "FAIL", f"+{diff_pct:.1f}% (+{diff_mb:.1f}MB)"
    if diff_pct > 15.0 and diff_mb > 20.0:
        return "WARN", f"+{diff_pct:.1f}% (+{diff_mb:.1f}MB)"
    return "PASS", f"{diff_mb:+.1f}MB"


def check_environment(base_env: dict[str, Any], cand_env: dict[str, Any]) -> list[str]:
    warnings: list[str] = []
    for key in ("os", "arch", "cpu", "gpu", "build_type", "backends", "ocio_enabled", "cpu_only"):
        bv = base_env.get(key)
        cv = cand_env.get(key)
        if bv is not None and cv is not None and bv != cv:
            warnings.append(f"environment.{key} mismatch: baseline={bv!r} vs candidate={cv!r}")
    return warnings


def main() -> int:
    parser = argparse.ArgumentParser(description="Compare YACut benchmark JSON snapshots.")
    parser.add_argument("baseline", type=Path, help="Path to baseline JSON snapshot")
    parser.add_argument("candidate", type=Path, help="Path to candidate JSON snapshot")
    parser.add_argument("--markdown", action="store_true", help="Emit Markdown report")
    args = parser.parse_args()

    if not args.baseline.exists() or not args.candidate.exists():
        print("Error: baseline or candidate file not found.", file=sys.stderr)
        return 2

    base = load_json(args.baseline)
    cand = load_json(args.candidate)

    env_warnings = check_environment(base.get("environment", {}), cand.get("environment", {}))
    base_map = {b["name"]: b for b in base.get("benchmarks", [])}
    cand_map = {c["name"]: c for c in cand.get("benchmarks", [])}

    overall_fail = False
    warn_count = 0
    fail_count = 0

    print(f"# Benchmark Comparison: `{base.get('git_commit', '?')}` (baseline) -> `{cand.get('git_commit', '?')}` (candidate)\n")
    if env_warnings:
        print("> **Environment Warnings**:")
        for w in env_warnings:
            print(f"> - {w}")
        print()

    # 1. 耗时与吞吐对比表
    print("## 1. Latency & Throughput\n")
    print("| Benchmark | Baseline Median (ms) | Candidate Median (ms) | Delta | Cand P95 (ms) | Throughput | Status |")
    print("| --- | ---: | ---: | ---: | ---: | ---: | :---: |")

    all_names = list(dict.fromkeys(list(base_map.keys()) + list(cand_map.keys())))
    for name in all_names:
        b = base_map.get(name)
        c = cand_map.get(name)
        if b is None and c is not None:
            tp = f"{c['throughput']:.1f} {c['unit']}"
            print(f"| `{name}` | — | {c['median_ms']:.3f} | NEW | {c['p95_ms']:.3f} | {tp} | NEW |")
            continue
        if b is not None and c is None:
            print(f"| `{name}` | {b['median_ms']:.3f} | — | MISSING | — | — | SKIP |")
            continue
        assert b is not None and c is not None
        status, note = classify_timing(name, c.get("category", b.get("category", "")), b, c)
        if status == "FAIL":
            overall_fail = True
            fail_count += 1
        elif status == "WARN":
            warn_count += 1
        tp = f"{c['throughput']:.1f} {c['unit']}"
        print(
            f"| `{name}` | {b['median_ms']:.3f} | {c['median_ms']:.3f} | {note} | "
            f"{c['p95_ms']:.3f} | {tp} | **{status}** |"
        )

    # 2. 内存水位对比表（VSS / RSS / PSS / GPU）
    print("\n## 2. Memory Watermark (VSS / RSS / PSS / GPU)\n")
    b_pm = base.get("process_memory", {})
    c_pm = cand.get("process_memory", {})
    if b_pm or c_pm:
        b_peak = b_pm.get("peak_rss_mb")
        c_peak = c_pm.get("peak_rss_mb")
        if b_peak is not None and c_peak is not None:
            dp = pct_delta(float(b_peak), float(c_peak))
            print(
                f"- **Process Peak RSS**: `{float(b_peak):.1f} MB` -> `{float(c_peak):.1f} MB` ({dp:+.1f}%)\n"
            )
    print("| Benchmark | Base PSS (MB) | Cand PSS (MB) | Cand RSS (MB) | Cand VSS (MB) | Cand GPU (MB) | PSS Delta | Status |")
    print("| --- | ---: | ---: | ---: | ---: | ---: | ---: | :---: |")
    for name in all_names:
        c = cand_map.get(name)
        if c is None or "memory" not in c:
            continue
        cm = c["memory"]
        b = base_map.get(name)
        bm = b.get("memory", {}) if b else {}
        status, note = classify_memory(bm, cm)
        if status == "FAIL":
            overall_fail = True
            fail_count += 1
        elif status == "WARN":
            warn_count += 1
        b_pss_s = f"{bm['pss_peak_mb']:.1f}" if "pss_peak_mb" in bm else "—"
        gpu_s = f"{cm['gpu_peak_mb']:.1f}" if cm.get("gpu_peak_mb") is not None else "—"
        print(
            f"| `{name}` | {b_pss_s} | {cm['pss_peak_mb']:.1f} | {cm['rss_peak_mb']:.1f} | "
            f"{cm['vss_peak_mb']:.1f} | {gpu_s} | {note} | {status} |"
        )

    # 3. 播放 / Scrub 呈现遥测（信息性参考，不触发 FAIL）
    pb_rows = [cand_map[n] for n in all_names if n in cand_map and "playback" in cand_map[n]]
    if pb_rows:
        print("\n## 3. Playback & Scrub Telemetry (Informational — Non-Gating)\n")
        print("| Benchmark | Presented / Expected | Dropped | Janks (>1.5x) | Severe (>3x) | Max Gap (ms) | Pres FPS |")
        print("| --- | ---: | ---: | ---: | ---: | ---: | ---: |")
        for c in pb_rows:
            p = c["playback"]
            print(
                f"| `{c['name']}` | {p['presented_frames']} / {p['expected_frames']} | "
                f"{p['dropped_frames']} | {p['jank_count']} | {p['severe_jank_count']} | "
                f"{p['max_frame_gap_ms']:.2f} | {p['presented_fps']:.1f} |"
            )

    summary = "FAIL" if overall_fail else ("WARN" if warn_count > 0 else "PASS")
    print(f"\n**Summary**: `{summary}` (fails={fail_count}, warns={warn_count})")
    return 1 if overall_fail else 0


if __name__ == "__main__":
    raise SystemExit(main())
