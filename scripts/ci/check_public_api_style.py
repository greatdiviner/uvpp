#!/usr/bin/env python3
"""Check public header style conventions for uvpp.

Rules (new violations fail; legacy findings live in public_api_style_baseline.json):
  1. SPDX-License-Identifier present in the first comment block.
  2. `#pragma once` is used (no include guards).
  3. No forwarding header that merely re-exports a single other uvpp header.
  4. New public class/struct/enum type names are PascalCase (no snake_case).
  5. New option structs use the `*Options` suffix, not `*Options` / `*Policy`.
  6. New headers live in the namespace matching their directory (`uvpp::<dir>`),
     except approved root/module umbrellas, the KCP family (see FLAT_NS_OK) and
     documented flat-facade exceptions.
  7. No `using namespace` directives in public headers.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
INC = ROOT / "include" / "uvpp"
BASELINE = Path(__file__).resolve().parent / "public_api_style_baseline.json"

# Root module umbrellas (`uvpp/core.h`, ...) and per-module umbrellas
# (`uvpp/signaling/signaling.h`, `uvpp/core/go.h`, ...) are allowed.
UMBRELLA_OK = {
    "core.h", "transport.h", "http.h", "kcp.h", "p2p.h", "pcdn.h", "registry.h",
    "resilience.h", "signaling.h", "store.h", "web.h", "observability.h",
    "platform.h", "rpc.h", "config.h", "quic.h", "relay.h", "discovery.h",
    "network.h", "all.h", "fwd.h",
}

# The KCP family is one namespace by design: `KcpConn`, `KcpStream`, `KcpOptions`,
# `KcpDemux`, `KcpNegotiator` are used together by P2P and signaling code, so the
# protocol headers declare in `uvpp` like `kcp.h` instead of splitting into
# `uvpp::transport`. Splitting one family across two namespaces would force every
# call site to qualify half of it.
FLAT_NS_OK = {"transport/kcp.h", "transport/kcp_wire.h", "transport/kcp_frame.h",
              "transport/kcp_conv.h", "transport/kcp_handshake.h", "transport/kcp_session.h",
              "transport/kcp_migration.h", "transport/kcp_stream.h", "transport/kcp_auth.h"}

TYPE_RE = re.compile(r"\b(?:class|struct|enum(?:\s+class)?)\s+(?:UVPP_API\s+)?([A-Za-z_]\w*)\b")
SNAKE_TYPE_RE = re.compile(r"^[a-z][a-z0-9]*_[a-z0-9_]*$")
BAD_OPTION_RE = re.compile(r"\w+(?:Options|Policy)$")
NS_RE = re.compile(r"namespace\s+([A-Za-z_][\w:]*)\s*\{")
USING_NS_RE = re.compile(r"^\s*using\s+namespace\s+\w+", re.M)


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def find_violations(path: Path) -> list[tuple[str, str]]:
    rel = path.relative_to(ROOT).as_posix()
    raw = path.read_text(errors="ignore")
    code = strip_comments(raw)
    out: list[tuple[str, str]] = []
    head = "\n".join(raw.splitlines()[:12])
    if "SPDX-License-Identifier:" not in head:
        out.append(("spdx", rel))
    if "#pragma once" not in raw:
        out.append(("pragm-once", rel))
    # forwarding header: only one uvpp include and no declarations
    includes = re.findall(r'^\s*#include\s*[<"]([^>"]+)[>"]', raw, re.M)
    uvpp_incs = [i for i in includes if i.startswith("uvpp/")]
    body = re.sub(r"^\s*#(?:include|pragma).*$", "", code, flags=re.M)
    body = re.sub(r"#if.*|#endif.*|#else.*", "", body, flags=re.M).strip()
    if not body and len(uvpp_incs) == 1 and path.name not in UMBRELLA_OK:
        out.append(("forwarding-header", rel))
    for m in TYPE_RE.finditer(code):
        name = m.group(1)
        if name in ("final",):
            continue
        if SNAKE_TYPE_RE.match(name):
            out.append(("snake-case-type", f"{rel}:{name}"))
        if BAD_OPTION_RE.search(name) and not name.endswith("Options"):
            out.append(("legacy-option-suffix", f"{rel}:{name}"))
    if USING_NS_RE.search(code):
        out.append(("using-namespace", rel))
    # namespace matches directory for non-root headers
    parts = path.relative_to(INC).parts
    flat_ok = path.relative_to(INC).as_posix() in FLAT_NS_OK
    if len(parts) == 2 and path.name not in UMBRELLA_OK and not flat_ok:
        expected = parts[0]
        if not re.search(rf"\bnamespace\s+{re.escape(expected)}\b", code):
            if "namespace uvpp" in code or "namespace " in code:
                out.append(("namespace-directory", f"{rel}:expected-uvpp::{expected}"))
    elif len(parts) > 2 and path.name not in UMBRELLA_OK and not flat_ok:
        expected = parts[0]
        if not re.search(rf"\bnamespace\s+{re.escape(expected)}\b", code):
            if "namespace uvpp" in code or "namespace " in code:
                out.append(("namespace-directory", f"{rel}:expected-uvpp::{expected}"))
    return out


def collect() -> list[tuple[str, str]]:
    out: list[tuple[str, str]] = []
    for p in sorted(INC.rglob("*.h")):
        out.extend(find_violations(p))
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--update-baseline", action="store_true")
    ap.add_argument("--report", action="store_true")
    args = ap.parse_args()
    found = collect()
    if args.update_baseline:
        data = {}
        for rule, item in found:
            data.setdefault(rule, []).append(item)
        BASELINE.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n")
        print(f"public API style baseline updated: {len(found)} legacy finding(s)")
        return 0
    baseline = {}
    if BASELINE.exists():
        baseline = json.loads(BASELINE.read_text())
    allowed = {item for items in baseline.values() for item in items}
    new = [v for v in found if v[1] not in allowed]
    if args.report:
        by_rule: dict[str, int] = {}
        for rule, _ in found:
            by_rule[rule] = by_rule.get(rule, 0) + 1
        print("public API style report:")
        for rule, n in sorted(by_rule.items()):
            print(f"  {rule}: {n}")
        print(f"  legacy baseline: {len(allowed)}; new violations: {len(new)}")
    if new:
        print(f"public API style check: {len(new)} new violation(s)")
        for rule, item in new[:80]:
            print(f"  [{rule}] {item}")
        return 1
    print(f"public API style check: OK ({len(found)} baseline findings, 0 new)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
