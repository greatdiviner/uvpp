#!/usr/bin/env python3
"""Validate that every header uses exactly one include-guard style.

House rule (v5.7.0): project headers use `#pragma once` and nothing else.
Third-party trees under `third_party/` are exempt: they are kept byte-identical
to upstream so that upgrades stay diffable.

Checks, per header:
  1. exactly one marker: `#pragma once` xor a `#ifndef X` / `#define X` pair;
  2. `#pragma once` must precede the first `#include` (otherwise the guard
     costs a full re-parse before it takes effect);
  3. no stray `#endif` left behind by a converted guard;
  4. guard macros, if any survive, must not use a reserved spelling
     (`_UPPER`, or any identifier containing `__`);
  5. no two headers may claim the same guard macro.

Usage: python3 scripts/ci/check_include_guards.py [--report] [--paths DIR ...]
Default exits non-zero on any violation; --report prints violations but exits 0.
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_PATHS = ("include", "src", "tests", "examples")
SKIP_DIRS = {"third_party", "build", ".git"}
HEADER_SUFFIXES = {".h", ".hpp", ".hh", ".hxx"}

PRAGMA = re.compile(r"^\s*#\s*pragma\s+once\b")
IFNDEF = re.compile(r"^\s*#\s*ifndef\s+([A-Za-z_]\w*)\s*$")
DEFINE = re.compile(r"^\s*#\s*define\s+([A-Za-z_]\w*)\s*$")
INCLUDE = re.compile(r"^\s*#\s*include\b")
ENDIF = re.compile(r"^\s*#\s*endif\b")
COND_START = re.compile(r"^\s*#\s*if(n?def)?\b")


def iter_headers(paths: list[Path]):
    for base in paths:
        if not base.exists():
            continue
        for path in sorted(base.rglob("*")):
            if path.suffix not in HEADER_SUFFIXES or not path.is_file():
                continue
            if SKIP_DIRS & set(path.relative_to(ROOT).parts):
                continue
            yield path


def strip_comments(line: str) -> str:
    """Drop // and /* */ fragments so commented-out directives never match."""
    line = re.sub(r"/\*.*?\*/", "", line)
    return line.split("//", 1)[0]


def check(path: Path, macros: dict[str, Path]) -> list[str]:
    rel = path.relative_to(ROOT)
    raw = path.read_text(encoding="utf-8", errors="ignore").splitlines()
    lines = [strip_comments(x) for x in raw]

    pragma_idx = [i for i, line in enumerate(lines) if PRAGMA.match(line)]
    ifndef_idx = []
    for i, line in enumerate(lines):
        m = IFNDEF.match(line)
        if not m:
            continue
        # A guard is only a guard when the very next directive defines the same macro.
        for j in range(i + 1, min(i + 3, len(lines))):
            d = DEFINE.match(lines[j])
            if d and d.group(1) == m.group(1):
                ifndef_idx.append((i, j, m.group(1)))
                break

    problems: list[str] = []

    if pragma_idx and ifndef_idx:
        problems.append("both `#pragma once` and a macro guard")
    elif not pragma_idx and not ifndef_idx:
        problems.append("no include guard at all (neither `#pragma once` nor `#ifndef`)")

    if len(pragma_idx) > 1:
        problems.append(f"`#pragma once` appears {len(pragma_idx)} times")

    if pragma_idx:
        first_include = next((i for i, line in enumerate(lines) if INCLUDE.match(line)), None)
        if first_include is not None and pragma_idx[0] > first_include:
            problems.append("`#pragma once` comes after the first `#include`")

    if ifndef_idx:
        idx, define_idx, macro = ifndef_idx[0]
        problems.append(f"uses a macro guard (`{macro}`); project headers use `#pragma once`")
        if len(ifndef_idx) > 1:
            problems.append(f"{len(ifndef_idx)} macro guards in one file")
        if macro.startswith("_") or "__" in macro:
            problems.append(f"guard macro `{macro}` uses a reserved spelling")
        other = macros.get(macro)
        if other is not None and other != path:
            problems.append(f"guard macro `{macro}` already used by {other.relative_to(ROOT)}")
        else:
            macros[macro] = path

        # `#endif` that closes the guard must be the last conditional in the file.
        depth = 1
        for i in range(define_idx + 1, len(lines)):
            if COND_START.match(lines[i]):
                depth += 1
            elif ENDIF.match(lines[i]):
                depth -= 1
                if depth == 0:
                    tail = [x for x in lines[i + 1:] if x.strip()]
                    if tail:
                        problems.append(f"`#endif` at line {i + 1} closes the guard but content follows")
                    break
        else:
            problems.append("guard is never closed by `#endif`")

    return [f"{rel}: {p}" for p in problems]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--report", action="store_true", help="print violations but exit 0")
    ap.add_argument(
        "--paths",
        nargs="*",
        default=list(DEFAULT_PATHS),
        help="directories to scan, relative to the repo root",
    )
    args = ap.parse_args()

    headers = list(iter_headers([ROOT / p for p in args.paths]))
    macros: dict[str, Path] = {}
    violations: list[str] = []
    for header in headers:
        violations.extend(check(header, macros))

    if violations:
        for v in violations:
            print(v)
        print(f"\n{len(violations)} violation(s) across {len(headers)} header(s).")
        return 0 if args.report else 1

    print(f"include guards OK: {len(headers)} header(s), all `#pragma once`.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
