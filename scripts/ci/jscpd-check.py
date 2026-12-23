#!/usr/bin/env python3
"""对 `src` 目录运行可选的 jscpd 代码重复检查（支持全量阈值 + diff 增量双门禁）。

设计约束（参考 `scripts/ci/clang-tidy-diff.py`）：
- 默认仅扫描 `src` 目录，避免测试夹具、第三方库与构建产物干扰统计；
- 可选执行：未检测到 Node.js 环境（`node`）时，不安装、不运行，打印提示并直接返回 0；
- 若存在 Node.js 环境：优先复用已安装的 `jscpd`，否则通过 `npx --yes jscpd`（或 `npm install -g jscpd`）自动安装并运行；
- 支持双门禁：
  1. 全量水位门禁（`--threshold`，默认 0.5%）；
  2. 增量 Delta 门禁（传入 `--base <git-ref>` 时启用）：基于全量 `jscpd-report.json` 与
     `git diff -U0 <base>...HEAD` 新增/修改行号求交集，只拦本次改动行直接命中的重复块
     （`--max-new-clones`，默认 0），既不连坐存量重复，也能抓到从旧代码复制到新代码的情况。
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
from typing import Dict, List, Optional, Sequence, Tuple

LineRange = Tuple[int, int]
HUNK_RE = re.compile(r"^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@")


def _resolve_jscpd_cmd(
    repo_root: pathlib.Path, jscpd_bin: str
) -> Optional[List[str]]:
    """检测运行环境并返回 jscpd 调用命令；无 Node.js 环境时返回 None。"""
    if shutil.which("node") is None:
        return None

    direct = shutil.which(jscpd_bin)
    if direct is not None:
        return [direct]

    npx = shutil.which("npx")
    if npx is not None:
        return [npx, "--yes", "jscpd"]

    npm = shutil.which("npm")
    if npm is not None:
        print("检测到 Node.js 与 npm，但未找到 jscpd/npx，正在安装 jscpd ...")
        install = subprocess.run(
            [npm, "install", "-g", "jscpd"],
            cwd=str(repo_root),
            check=False,
        )
        if install.returncode != 0:
            print(
                f"[WARN] 安装 jscpd 失败（exit={install.returncode}），跳过重复检查。"
            )
            return None
        installed = shutil.which(jscpd_bin)
        if installed is not None:
            return [installed]

    return None


def _normalize_rel_path(
    raw_path: str, repo_root: pathlib.Path, target_dir: pathlib.Path
) -> str:
    """把 jscpd / git 输出的路径统一为相对仓库根目录的小写 POSIX 路径。"""
    cleaned = raw_path.replace("\\", "/").strip()
    candidate = pathlib.Path(cleaned)
    resolved: Optional[pathlib.Path] = None

    if candidate.is_absolute():
        resolved = candidate.resolve()
    else:
        for base in (repo_root, target_dir):
            probe = (base / candidate).resolve()
            if probe.exists():
                resolved = probe
                break

    if resolved is not None:
        try:
            return resolved.relative_to(repo_root).as_posix().lower()
        except ValueError:
            pass
    return cleaned.lstrip("./").lower()


def _added_line_ranges(
    repo_root: pathlib.Path, base: str
) -> Dict[str, List[LineRange]]:
    """解析 `git diff -U0 <base>...HEAD`，返回每个改动文件的新增/修改行号闭区间列表。"""
    result = subprocess.run(
        [
            "git",
            "-c",
            "core.quotepath=false",
            "diff",
            "-U0",
            "--diff-filter=ACMR",
            f"{base}...HEAD",
        ],
        cwd=str(repo_root),
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if result.returncode != 0:
        raise SystemExit(f"git diff 失败（base={base}）：{result.stderr.strip()}")

    ranges: Dict[str, List[LineRange]] = {}
    current_file: Optional[str] = None
    for line in result.stdout.splitlines():
        if line.startswith("+++ "):
            target = line[4:].strip()
            if target == "/dev/null":
                current_file = None
            else:
                if target.startswith("b/"):
                    target = target[2:]
                current_file = target.replace("\\", "/").lower()
            continue
        if current_file is None or not line.startswith("@@ "):
            continue
        match = HUNK_RE.match(line)
        if not match:
            continue
        start = int(match.group(1))
        count = int(match.group(2)) if match.group(2) is not None else 1
        if count <= 0:
            continue
        ranges.setdefault(current_file, []).append((start, start + count - 1))
    return ranges


def _overlaps(start: int, end: int, ranges: Sequence[LineRange]) -> bool:
    for r_start, r_end in ranges:
        if start <= r_end and r_start <= end:
            return True
    return False


def _extract_span(file_obj: dict) -> Tuple[str, int, int]:
    name = str(file_obj.get("name", ""))
    start = int(
        file_obj.get("startLoc", {}).get("line", file_obj.get("start", 0))
    )
    end = int(file_obj.get("endLoc", {}).get("line", file_obj.get("end", start)))
    return name, start, end


def _check_delta_clones(
    report_path: pathlib.Path,
    repo_root: pathlib.Path,
    target_dir: pathlib.Path,
    base: str,
    max_new_clones: int,
) -> int:
    if not report_path.is_file():
        print(f"[WARN] 未找到 {report_path}，无法执行增量重复检查。")
        return 1

    added = _added_line_ranges(repo_root, base)
    if not added:
        print(f"[ OK ] 相对 {base} 无新增/修改代码行，跳过增量重复检查。")
        return 0

    with report_path.open("r", encoding="utf-8") as handle:
        report = json.load(handle)

    duplicates = report.get("duplicates", [])
    hit_clones: List[Tuple[str, int, int, str, int, int, int, int]] = []

    for dup in duplicates:
        f1_raw, s1, e1 = _extract_span(dup.get("firstFile", {}))
        f2_raw, s2, e2 = _extract_span(dup.get("secondFile", {}))
        f1 = _normalize_rel_path(f1_raw, repo_root, target_dir)
        f2 = _normalize_rel_path(f2_raw, repo_root, target_dir)

        hit1 = f1 in added and _overlaps(s1, e1, added[f1])
        hit2 = f2 in added and _overlaps(s2, e2, added[f2])
        if hit1 or hit2:
            hit_clones.append(
                (
                    f1,
                    s1,
                    e1,
                    f2,
                    s2,
                    e2,
                    int(dup.get("lines", 0)),
                    int(dup.get("tokens", 0)),
                )
            )

    if len(hit_clones) > max_new_clones:
        print(
            f"\n[FAIL] 增量重复检查失败（基线 {base}）："
            f"本次变更行命中 {len(hit_clones)} 个重复块（允许上限 {max_new_clones}）："
        )
        for f1, s1, e1, f2, s2, e2, lines, tokens in hit_clones:
            print(
                f"  - {f1} [{s1}-{e1}] <-> {f2} [{s2}-{e2}] "
                f"({lines} lines, {tokens} tokens)"
            )
        return 1

    print(
        f"[ OK ] 增量重复检查通过（基线 {base}，"
        f"新增/触碰重复块: {len(hit_clones)} <= {max_new_clones}）。"
    )
    return 0


def main(argv: Sequence[str]) -> int:
    parser = argparse.ArgumentParser(
        description="可选的 jscpd 代码重复检查（默认仅检查 src 目录，支持 --base 增量门禁）"
    )
    parser.add_argument(
        "--target",
        default="src",
        help="要检查的目录（相对仓库根目录，默认: src）",
    )
    parser.add_argument(
        "--min-lines",
        type=int,
        default=30,
        help="判定重复块的最小行数（默认: 30）",
    )
    parser.add_argument(
        "--min-tokens",
        type=int,
        default=150,
        help="判定重复块的最小 token 数（默认: 150）",
    )
    # 严格口径：只统计「成块」的复制粘贴，忽略十几行的样板片段。
    # 实测基线约 0.07%（2 个重复块），阈值 0.5% 留出充裕余量，
    # 配合 --base / --max-new-clones 0 对本次变更行实施零新增重复块门禁。
    parser.add_argument(
        "--threshold",
        type=float,
        default=0.5,
        help="最大允许重复率百分比（默认: 0.5，超过则返回非零退出码）",
    )
    parser.add_argument(
        "--base",
        default=None,
        help="可选：对比基线 git ref（如 origin/master），启用新增/修改行增量重复门禁",
    )
    parser.add_argument(
        "--max-new-clones",
        type=int,
        default=0,
        help="增量模式下允许本次变更行命中的最大重复块数（默认: 0）",
    )
    parser.add_argument(
        "--reporters",
        default="console",
        help="jscpd 报告格式（默认: console）",
    )
    parser.add_argument(
        "--ignore",
        # cocoa_window / win32_window 是 pimpl 惯用法在两个平台的必然对称（类尾声明、
        # 私有 impl_ 与 friend 完全同构），抽出来只能靠宏或 CRTP，可读性反而下降。
        # ohos/ 为鸿蒙平台独立后端实现，按平台目录隔离忽略重复检查。
        default="**/build/**,**/third_party/**,**/shaders/**,**/*_shaders.hpp,"
        "**/cocoa_window.hpp,**/win32_window.hpp,**/ohos/**,**/OHOS/**",
        help="忽略的文件 glob（逗号分隔）",
    )
    parser.add_argument(
        "--jscpd",
        default="jscpd",
        help="jscpd 可执行文件名或路径（默认: jscpd）",
    )
    args = parser.parse_args(argv)

    repo_root = pathlib.Path(__file__).resolve().parents[2]
    target_dir = (repo_root / args.target).resolve()
    if not target_dir.is_dir():
        print(f"未找到目标目录 {target_dir}，跳过 jscpd 检查。")
        return 0

    base_cmd = _resolve_jscpd_cmd(repo_root, args.jscpd)
    if base_cmd is None:
        print("未检测到可用的 Node.js 环境（node），跳过 jscpd 安装与重复检查。")
        return 0

    reporter_list = [r.strip() for r in args.reporters.split(",") if r.strip()]
    if args.base is not None and "json" not in reporter_list:
        reporter_list.append("json")
    reporters_arg = ",".join(reporter_list) if reporter_list else "console"

    with tempfile.TemporaryDirectory(prefix="yacut-jscpd-") as tmp_dir:
        cmd: List[str] = [
            *base_cmd,
            str(target_dir),
            "--min-lines",
            str(args.min_lines),
            "--min-tokens",
            str(args.min_tokens),
            "--reporters",
            reporters_arg,
            "--ignore",
            args.ignore,
        ]
        if args.base is not None:
            cmd.extend(["--output", tmp_dir])
        if args.threshold is not None:
            cmd.extend(["--threshold", str(args.threshold)])

        rel_target = target_dir.relative_to(repo_root).as_posix()
        print(f"运行 jscpd 重复检查（目录: {rel_target}）：{' '.join(cmd)}")
        result = subprocess.run(cmd, cwd=str(repo_root), check=False)

        delta_rc = 0
        if args.base is not None:
            report_path = pathlib.Path(tmp_dir) / "jscpd-report.json"
            delta_rc = _check_delta_clones(
                report_path, repo_root, target_dir, args.base, args.max_new_clones
            )

        if result.returncode != 0:
            print(f"\njscpd 全量重复检查未通过（exit={result.returncode}）。")
            return result.returncode
        if delta_rc != 0:
            return delta_rc

    print("\njscpd 重复检查完成。")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
