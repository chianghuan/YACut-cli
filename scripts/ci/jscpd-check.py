#!/usr/bin/env python3
"""对 `src` 目录运行可选的 jscpd 代码重复检查。

设计约束（参考 `scripts/ci/clang-tidy-diff.py`）：
- 默认仅扫描 `src` 目录，避免测试夹具、第三方库与构建产物干扰统计；
- 可选执行：未检测到 Node.js 环境（`node`）时，不安装、不运行，打印提示并直接返回 0；
- 若存在 Node.js 环境：优先复用已安装的 `jscpd`，否则通过 `npx --yes jscpd`（或 `npm install -g jscpd`）自动安装并运行；
- 支持通过 CLI 传入阈值与最小块大小，便于在 CI 或本地按需收紧门禁。
"""

from __future__ import annotations

import argparse
import pathlib
import shutil
import subprocess
import sys
from typing import List, Optional, Sequence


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


def main(argv: Sequence[str]) -> int:
    parser = argparse.ArgumentParser(
        description="可选的 jscpd 代码重复检查（默认仅检查 src 目录）"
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
    # 实测基线约 1.05%（9 个重复块），阈值 1.3% 留出约 24% 余量：
    # 新增一整块成规模复制会立刻触发，而零散样板不会造成误红。
    parser.add_argument(
        "--threshold",
        type=float,
        default=1.3,
        help="最大允许重复率百分比（默认: 1.3，超过则返回非零退出码）",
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
        default="**/build/**,**/third_party/**,**/shaders/**,**/*_shaders.hpp,"
        "**/cocoa_window.hpp,**/win32_window.hpp",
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

    cmd: List[str] = [
        *base_cmd,
        str(target_dir),
        "--min-lines",
        str(args.min_lines),
        "--min-tokens",
        str(args.min_tokens),
        "--reporters",
        args.reporters,
        "--ignore",
        args.ignore,
    ]
    if args.threshold is not None:
        cmd.extend(["--threshold", str(args.threshold)])

    rel_target = target_dir.relative_to(repo_root).as_posix()
    print(f"运行 jscpd 重复检查（目录: {rel_target}）：{' '.join(cmd)}")
    result = subprocess.run(cmd, cwd=str(repo_root), check=False)
    if result.returncode != 0:
        print(f"\njscpd 重复检查未通过（exit={result.returncode}）。")
        return result.returncode

    print("\njscpd 重复检查完成。")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
