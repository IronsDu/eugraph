#!/usr/bin/env python3
"""Lightweight documentation checks + INDEX generation.

Checks:
  - relative Markdown links resolve;
  - active docs (not docs/archive) do not reference missing repo files in backticks;
  - every active doc has a 状态/Status header (warning unless --strict).

Usage:
  python3 scripts/check_docs.py
  python3 scripts/check_docs.py --write-index
  python3 scripts/check_docs.py --strict
"""

from __future__ import annotations

import argparse
import re
import sys
import urllib.parse
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DOCS = ROOT / "docs"
LINK_RE = re.compile(r"\]\(([^)]+)\)")
CODE_PATH_RE = re.compile(r"`((?:src|tests|scripts|proto|web)/[^`\s]+)`")
STATUS_RE = re.compile(r"状态|Status", re.I)


def iter_docs():
    for p in sorted(DOCS.rglob("*.md")):
        yield p


def is_archive(p: Path) -> bool:
    return "archive" in p.parts


def check_links() -> list[str]:
    problems: list[str] = []
    for p in iter_docs():
        text = p.read_text(errors="replace")
        in_fence = False
        for line in text.splitlines():
            if line.lstrip().startswith("```"):
                in_fence = not in_fence
                continue
            if in_fence:
                continue
            for m in LINK_RE.finditer(line):
                target = m.group(1).strip()
                if target.startswith(("http://", "https://", "#", "mailto:")):
                    continue
                if any(ch in target for ch in "[]() "):
                    continue
                base = target.split("#", 1)[0].strip()
                if not base:
                    continue
                resolved = (p.parent / urllib.parse.unquote(base)).resolve()
                if not resolved.exists():
                    problems.append(f"broken link: {p.relative_to(ROOT)} -> {target}")
    return problems


def check_code_paths() -> list[str]:
    problems: list[str] = []
    for p in iter_docs():
        if is_archive(p):
            continue
        text = p.read_text(errors="replace")
        for m in CODE_PATH_RE.finditer(text):
            line_start = text.rfind("\n", 0, m.start()) + 1
            line_end = text.find("\n", m.end())
            line = text[line_start:line_end if line_end >= 0 else len(text)]
            if any(marker in line for marker in ("DuckDB", "规划", "未实现", "参考实现")):
                continue
            raw = m.group(1).rstrip(".,;:)")
            raw = raw.split(":", 1)[0].split("#", 1)[0]
            if any(ch in raw for ch in "*<>{}"):
                continue
            if not (ROOT / raw).exists():
                problems.append(f"missing code path: {p.relative_to(ROOT)} -> {raw}")
    return problems


def check_status(strict: bool) -> list[str]:
    problems: list[str] = []
    for p in iter_docs():
        if is_archive(p):
            continue
        head = "\n".join(p.read_text(errors="replace").splitlines()[:20])
        if not STATUS_RE.search(head):
            msg = f"missing status header: {p.relative_to(ROOT)}"
            problems.append(msg)
    if not strict:
        return []
    return problems


def title_of(p: Path) -> str:
    for line in p.read_text(errors="replace").splitlines():
        if line.startswith("#"):
            return line.lstrip("# ").strip()
    return p.stem


def status_of(p: Path) -> str:
    for line in p.read_text(errors="replace").splitlines()[:15]:
        if STATUS_RE.search(line):
            return line.strip().lstrip("> ").strip()
    return ""


def write_index() -> None:
    active, archived = [], []
    for p in iter_docs():
        if p.name == "INDEX.md" or p.name == "README.md":
            continue
        if "已迁移" in status_of(p):
            continue
        (archived if is_archive(p) else active).append(p)

    lines = [
        "# 文档索引",
        "",
        "> 由 `python3 scripts/check_docs.py --write-index` 生成；不要手工编辑。",
        "> 当前文档只列 active 区；历史设计/一次性分析见 [archive/README.md](archive/README.md)。",
        "",
        "## 当前文档",
        "",
        "| 文档 | 标题 | 状态 |",
        "|---|---|---|",
    ]
    for p in active:
        rel = p.relative_to(DOCS).as_posix()
        lines.append(f"| [{rel}]({rel}) | {title_of(p)} | {status_of(p)} |")
    lines += ["", "## 归档", "", "| 文档 | 标题 | 状态 |", "|---|---|---|"]
    for p in archived:
        rel = p.relative_to(DOCS).as_posix()
        lines.append(f"| [{rel}]({rel}) | {title_of(p)} | {status_of(p)} |")
    (DOCS / "INDEX.md").write_text("\n".join(lines) + "\n")
    print(f"wrote {DOCS / 'INDEX.md'} ({len(active)} active, {len(archived)} archived)")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--write-index", action="store_true")
    ap.add_argument("--strict", action="store_true", help="treat missing status headers as errors")
    args = ap.parse_args()
    problems = check_links() + check_code_paths() + check_status(args.strict)
    if args.write_index:
        write_index()
    if problems:
        print("\n".join(problems))
        print(f"\n{len(problems)} documentation problem(s)")
        return 1
    print("docs OK: links, active code paths, and status headers")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
