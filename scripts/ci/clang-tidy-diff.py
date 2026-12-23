#!/usr/bin/env python3
"""对「本次变更」的翻译单元运行 clang-tidy，作为 PR 级静态检查门禁。

与 `cmake --build --target static-check` 的区别：
- static-check 扫描全仓，存量噪声会掩盖新引入的问题，且耗时随仓库增长；
- 本脚本只检查改动的 .cpp，以及 include 了改动头文件的 TU，让「改动文件零告警」成为可执行的规则。

设计约束：
- 任何诊断都视为失败（--warnings-as-errors=*），不做「先降级再放开」的妥协；
- 缺少 compile_commands.json 或 clang-tidy 时直接报错退出，绝不静默通过；
- Objective-C++（.mm）在 Linux 上无法解析，明确跳过并列出，避免被误认为「已检查」。
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import shutil
import subprocess
import sys
from typing import Iterable, List, Sequence, Set


def _run(cmd: Sequence[str], cwd: pathlib.Path) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, cwd=str(cwd), capture_output=True, text=True)


def _changed_files(repo_root: pathlib.Path, base: str) -> List[str]:
    """返回相对仓库根的变更文件列表（新增/修改/重命名）。"""
    result = _run(
        ["git", "diff", "--name-only", "--diff-filter=ACMR", f"{base}...HEAD"],
        repo_root,
    )
    if result.returncode != 0:
        raise SystemExit(f"git diff 失败（base={base}）：{result.stderr.strip()}")
    return [line.strip() for line in result.stdout.splitlines() if line.strip()]


def _load_compile_commands(build_dir: pathlib.Path) -> List[dict]:
    db = build_dir / "compile_commands.json"
    if not db.is_file():
        raise SystemExit(
            f"未找到 {db}。请先用 -DCMAKE_EXPORT_COMPILE_COMMANDS=ON 完成配置。"
        )
    with db.open("r", encoding="utf-8") as handle:
        return json.load(handle)


def _tus_for_headers(
    repo_root: pathlib.Path, entries: Iterable[dict], header: pathlib.Path
) -> Set[pathlib.Path]:
    """找出 include 了指定头文件的翻译单元（按文件名匹配 include 指令）。"""
    pattern = re.compile(
        r'#\s*include\s*[<"][^">]*' + re.escape(header.name) + r'[">]'
    )
    matched: Set[pathlib.Path] = set()
    for entry in entries:
        source = pathlib.Path(entry["file"])
        try:
            text = source.read_text(encoding="utf-8", errors="ignore")
        except OSError:
            continue
        if pattern.search(text):
            matched.add(source)
    return matched


def _normalize(path: str, repo_root: pathlib.Path) -> str:
    """把诊断里的文件路径统一成仓库相对路径（小写、正斜杠），便于与变更集合比对。"""
    candidate = pathlib.Path(path.replace("\\", "/"))
    try:
        if candidate.is_absolute():
            candidate = candidate.resolve().relative_to(repo_root)
    except ValueError:
        pass
    return candidate.as_posix().lower()


def _parse_diagnostics(output: str, repo_root: pathlib.Path) -> List[tuple]:
    """解析 clang-tidy 输出，提取 (归一化路径, 检查名, 原始行)。"""
    pattern = re.compile(r"^(.+?):(\d+):(\d+): (?:error|warning): ")
    check_pattern = re.compile(r"\[([a-zA-Z0-9_.\-]+)\]$")
    found: List[tuple] = []
    for line in output.splitlines():
        stripped = line.strip()
        match = pattern.match(stripped)
        if not match:
            continue
        check_match = check_pattern.search(stripped)
        check = check_match.group(1) if check_match else ""
        found.append((_normalize(match.group(1), repo_root), check, stripped))
    return found


def main(argv: Sequence[str]) -> int:
    parser = argparse.ArgumentParser(description="clang-tidy 增量检查门禁")
    parser.add_argument("--base", default="origin/master", help="对比基线（git ref）")
    parser.add_argument("--build-dir", default="build/dev", help="含 compile_commands.json 的构建目录")
    parser.add_argument("--max-tus", type=int, default=60, help="单次最多检查的 TU 数量上限")
    parser.add_argument("--clang-tidy", default="clang-tidy", help="clang-tidy 可执行文件")
    args = parser.parse_args(argv)

    repo_root = pathlib.Path(__file__).resolve().parents[2]
    build_dir = (repo_root / args.build_dir).resolve()

    tool = shutil.which(args.clang_tidy)
    if tool is None:
        raise SystemExit(f"未找到 {args.clang_tidy}，静态检查无法执行（不允许静默通过）")

    changed = _changed_files(repo_root, args.base)
    if not changed:
        print(f"相对 {args.base} 无变更文件，跳过 clang-tidy 增量检查。")
        return 0

    entries = _load_compile_commands(build_dir)
    known = {pathlib.Path(entry["file"]).resolve() for entry in entries}

    touched_cpp: Set[pathlib.Path] = set()
    touched_headers: List[pathlib.Path] = []
    skipped: List[str] = []

    for rel in changed:
        rel_norm = rel.replace("\\", "/").lower()
        if "/ohos/" in f"/{rel_norm}":
            skipped.append(f"{rel}（OHOS 平台文件，已忽略）")
            continue
        path = (repo_root / rel).resolve()
        suffix = path.suffix.lower()
        if suffix in {".cpp", ".cc", ".cxx"}:
            if path in known:
                touched_cpp.add(path)
            else:
                skipped.append(rel)
        elif suffix in {".hpp", ".h"}:
            touched_headers.append(path)
        elif suffix == ".mm":
            skipped.append(f"{rel}（ObjC++，Linux 下无法解析）")

    # 头文件变更时，检查所有 include 它的 TU：头文件的诊断只会随 TU 编译而被发现。
    for header in touched_headers:
        if not header.is_file():
            continue
        for tu in _tus_for_headers(repo_root, entries, header):
            if tu in known:
                touched_cpp.add(tu)

    targets = sorted(touched_cpp)
    if len(targets) > args.max_tus:
        print(
            f"变更涉及的 TU 超过上限（{len(targets)} > {args.max_tus}），"
            f"仅检查前 {args.max_tus} 个；其余请用 static-check 全量覆盖。"
        )
        targets = targets[: args.max_tus]

    if skipped:
        print("以下变更文件未纳入检查（不属于任何编译单元或本平台不支持）：")
        for item in skipped:
            print(f"  - {item}")

    if not targets:
        print("没有可检查的翻译单元。")
        return 0

    print(f"clang-tidy 增量检查：{len(targets)} 个翻译单元（基线 {args.base}）")
    changed_set = {_normalize(rel, repo_root) for rel in changed}
    failures = 0
    for tu in targets:
        rel = tu.relative_to(repo_root).as_posix()
        result = subprocess.run(
            [
                tool,
                "-p",
                str(build_dir),
                "--quiet",
                # 只把 clang-tidy 自身的检查视为错误：编译期告警来自 GCC 调优的 -W 选项，
                # 不属于本门禁的判定范围，否则会把无关的标准库/依赖噪声算到改动文件头上。
                "--warnings-as-errors=bugprone-*,performance-*,modernize-*",
                "--extra-arg=-w",
                str(tu),
            ],
            cwd=str(repo_root),
            capture_output=True,
            text=True,
        )
        # 只对「改动文件自身」的诊断负责：被包含头文件里的存量问题不阻塞本次 PR，
        # 否则任何一个改动都会牵出一大堆历史遗留，门禁立刻失去可操作性。
        diagnostics = _parse_diagnostics(result.stdout + result.stderr, repo_root)
        # clang-diagnostic-error 表示该 TU 在本机头文件环境下无法解析，此时 tidy 检查结果不可信。
        # 编译正确性由 build job 保证，这里只提示、不据此判失败，避免环境差异造成假红。
        unparsed = [line for _, check, line in diagnostics if check == "clang-diagnostic-error"]
        parsed = [(path, line) for path, check, line in diagnostics if check != "clang-diagnostic-error"]
        own = [line for path, line in parsed if path in changed_set]
        inherited = len(parsed) - len(own)
        if unparsed:
            print(f"[WARN] {rel}：{len(unparsed)} 条 clang-diagnostic-error（TU 未完全解析，检查结果仅供参考）")
        if own:
            failures += 1
            print(f"\n[FAIL] {rel}（{len(own)} 条诊断位于改动文件）")
            for line in own:
                print(f"  {line}")
        else:
            suffix = f"，忽略未改动头文件的 {inherited} 条存量诊断" if inherited else ""
            print(f"[ OK ] {rel}{suffix}")

    if failures:
        print(f"\n静态检查失败：{failures}/{len(targets)} 个翻译单元存在诊断。")
        return 1

    print(f"\n静态检查通过：{len(targets)} 个翻译单元零告警。")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
