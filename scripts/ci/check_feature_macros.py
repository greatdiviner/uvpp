#!/usr/bin/env python3
"""Feature-switch hygiene: one option, one macro, binary value, no dual form.

What this guards, and why each rule exists:

1. **Every `UVPP_HAS_*` used anywhere is declared in `include/uvpp/features.h`.**
   A feature macro that only sometimes exists is not a switch but a trap: the
   same header then means different things depending on the build, and
   `#if defined(X)` silently reads as "off" for a consumer who forgot `-D`.
2. **No `defined(UVPP_HAS_*)` in the tree.** With rule 1 in force the value is
   always present, so the only correct spelling is `#if UVPP_HAS_X`. The dual
   form `#if defined(X) && X` is how the old tree ended up with 11 macros
   defined only when ON.
3. **Every publish site writes `=1` or `=0` explicitly.** A bare
   `UVPP_HAS_X` (no value) is a third state and hides which side is being
   published.
4. **`features.h` lists exactly the macros CMake publishes.** Drift here means
   a raw source-drop build disagrees with a CMake build.
5. **Every published macro is named after its own option.** `UVPP_HAS_<NAME>`
   must be spelled exactly like `option(UVPP_<NAME>)`, so either name can be
   mechanically derived from the other. The only exceptions are *derived
   capabilities* - macros computed from several switches, which no option of
   their own controls - listed in `DERIVED_MACROS` below.

Exit code 0 when clean, 1 with one line per finding otherwise.
"""

from __future__ import annotations

import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
FEATURES = ROOT / "include" / "uvpp" / "features.h"
SCAN_SUFFIXES = {".h", ".hh", ".hpp", ".cc", ".cpp", ".cmake", ".txt", ".c"}
SKIP_DIRS = {"build", "build-nokcp", "build-nomig", "build-ex", "third_party", ".git"}


# Macros that are computed from several switches rather than owned by one option.
DERIVED_MACROS = {
    "UVPP_HAS_P2P_QUIC",       # UVPP_HAS_NGTCP2 (ngtcp2 is the only QUIC backend)
    "UVPP_HAS_PCDN_SQLITE",    # (UVPP_PLUGIN_STORE_SQLITE OR UVPP_PLUGIN_STORE_SQLCIPHER)
}


def declared_options(text: str) -> set[str]:
    return set(re.findall(r"^option\((UVPP_[A-Z0-9_]+)", text, re.M))


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def iter_sources() -> list[pathlib.Path]:
    out = []
    for path in ROOT.rglob("*"):
        if any(part in SKIP_DIRS or part.startswith("build-") for part in path.parts):
            continue
        if path.suffix in SCAN_SUFFIXES and path.is_file():
            out.append(path)
    return out


def declared_macros() -> set[str]:
    text = FEATURES.read_text(encoding="utf-8")
    return set(re.findall(r"^#ifndef (UVPP_HAS_[A-Z0-9_]+)$", text, re.M))


def cmake_published() -> set[str]:
    text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    block = re.search(r"set\(UVPP_FEATURE_MACROS(.*?)\)", text, re.S)
    if block is None:
        return set()
    return set(re.findall(r"UVPP_HAS_[A-Z0-9_]+", block.group(1)))


def main() -> int:
    declared = declared_macros()
    published = cmake_published()
    findings: list[str] = []

    if not declared:
        findings.append("features.h: no UVPP_HAS_* declared")

    for macro in sorted(published - declared):
        findings.append(f"features.h: missing default for {macro} (published by CMake)")
    for macro in sorted(declared - published):
        findings.append(f"CMakeLists.txt: {macro} is declared but never published")

    used: set[str] = set()
    for path in iter_sources():
        rel = path.relative_to(ROOT).as_posix()
        text = path.read_text(encoding="utf-8", errors="ignore")
        used.update(re.findall(r"\bUVPP_HAS_[A-Z0-9_]+", strip_comments(text)))
        used.discard("UVPP_HAS_X")
        if path == FEATURES:
            continue
        for lineno, line in enumerate(text.splitlines(), 1):
            if "defined(UVPP_HAS_" in line:
                findings.append(f"{rel}:{lineno}: `defined(UVPP_HAS_*)` is banned, use `#if UVPP_HAS_X`")
            if re.search(r"#(if|elif)\b[^\n]*\bUVPP_HAS_[A-Z0-9_]+\b(?!\s*[=!<>])", line) is None:
                continue
        # publish sites must carry an explicit value
        for lineno, line in enumerate(text.splitlines(), 1):
            if re.match(r"\s*#\s*(ifndef|if)\b.*UVPP_HAS_", line) and "#define UVPP_HAS_" in line:
                findings.append(f"{rel}:{lineno}: header-side default; the switch belongs to CMake")
            if re.match(r"\s*#\s*define UVPP_HAS_[A-Z0-9_]+ ", line):
                findings.append(f"{rel}:{lineno}: header-side define; the switch belongs to CMake")
            if "target_compile_definitions" in line and re.search(r"UVPP_HAS_[A-Z0-9_]+\s*$", line):
                findings.append(f"{rel}:{lineno}: publish site without =0/=1")

    for macro in sorted(used - declared):
        findings.append(f"features.h: {macro} is used in the tree but never declared")

    options = declared_options((ROOT / "CMakeLists.txt").read_text(encoding="utf-8"))
    for macro in sorted(published - DERIVED_MACROS):
        option = "UVPP_" + macro[len("UVPP_HAS_"):]
        if option not in options:
            findings.append(
                f"CMakeLists.txt: {macro} has no option named {option} "
                "(rename the macro, or register it in DERIVED_MACROS)")

    if findings:
        for item in findings:
            print(item)
        print(f"feature macro check: {len(findings)} problem(s)")
        return 1
    print(f"feature macro check: OK ({len(declared)} macros, always 0/1, single spelling)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
