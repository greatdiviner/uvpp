#!/usr/bin/env python3
"""Freeze the uvpp.v1 control-plane Protobuf wire contract.

Compares proto/uvpp/v1/*.proto against the snapshots in proto/lock/*.lock and
fails on any change that breaks an already-published peer:

  * a message field is removed (unless its number is `reserved`) or renamed
  * a field changes type or number, or a number is reused for another field
  * an enum value is removed, renamed, renumbered, or a retired number is reused
  * a message / enum disappears

Additive changes (new message, new field, new enum value) are allowed and
should be committed together with a refreshed lock file:

    python3 scripts/ci/check_proto_frozen.py --write

Usage:
    python3 scripts/ci/check_proto_frozen.py            # check (CI)
    python3 scripts/ci/check_proto_frozen.py --write    # regenerate locks
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PROTO_DIR = ROOT / "proto"
LOCK_DIR = PROTO_DIR / "lock"

_TOKEN_RE = re.compile(r'"[^"]*"|-?\d+|[A-Za-z_][A-Za-z0-9_.]*|[<>,;={}\[\]]')


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def _tokens(text: str):
    return _TOKEN_RE.findall(strip_comments(text))


def _parse_body(tokens, i):
    """Parse `{ ... }` starting at the `{` token index; return (inner tokens, next index)."""
    assert tokens[i] == "{"
    depth = 0
    start = i + 1
    while i < len(tokens):
        if tokens[i] == "{":
            depth += 1
        elif tokens[i] == "}":
            depth -= 1
            if depth == 0:
                return tokens[start:i], i + 1
        i += 1
    raise ValueError("unbalanced braces in .proto")


def _split_statements(tokens):
    """Split tokens into ';'-terminated statements, keeping nested braces intact."""
    out, cur, depth = [], [], 0
    for t in tokens:
        cur.append(t)
        if t == "{":
            depth += 1
        elif t == "}":
            depth -= 1
            if depth == 0:
                out.append(cur)
                cur = []
        elif t == ";" and depth == 0:
            out.append(cur)
            cur = []
    if cur:
        out.append(cur)
    return out


def _parse_reserved(stmt):
    """Return (numbers, names) from a `reserved ... ;` statement."""
    numbers, names = set(), set()
    j = 1
    while j < len(stmt):
        t = stmt[j]
        if t == ";":
            break
        if t.isdigit():
            if j + 2 < len(stmt) and stmt[j + 1] == "to" and stmt[j + 2].isdigit():
                numbers.update(range(int(t), int(stmt[j + 2]) + 1))
                j += 3
            else:
                numbers.add(int(t))
                j += 1
        elif t in {"max", "to"}:
            numbers.add(t)
            j += 1
        elif t.startswith('"'):
            names.add(t.strip('"'))
            j += 1
        else:
            j += 1
    return numbers, names


def parse_proto(text: str) -> dict:
    tokens = _tokens(text)
    out = {"package": None, "messages": {}, "field_types": {}, "reserved": {},
           "enums": {}, "reserved_names": {}}
    i = 0
    while i < len(tokens):
        t = tokens[i]
        if t == "package":
            out["package"] = tokens[i + 1]
            i += 3
        elif t == "enum":
            name = tokens[i + 1]
            body, i = _parse_body(tokens, i + 2)
            values = {}
            for stmt in _split_statements(body):
                if len(stmt) >= 4 and stmt[0] in ("option", "reserved"):
                    continue
                if len(stmt) >= 3 and stmt[1] == "=" and re.fullmatch(r"-?\d+", stmt[2]):
                    values[stmt[0]] = int(stmt[2])
            out["enums"][name] = values
        elif t == "message":
            name = tokens[i + 1]
            body, i = _parse_body(tokens, i + 2)
            fields, types, reserved, reserved_names = {}, {}, set(), set()
            for stmt in _split_statements(body):
                if not stmt:
                    continue
                if stmt[0] == "option":
                    continue
                if stmt[0] == "reserved":
                    nums, names = _parse_reserved(stmt)
                    reserved |= {n for n in nums if isinstance(n, int)}
                    reserved_names |= names
                    continue
                if stmt[0] in ("message", "enum"):
                    # nested type: not used in uvpp.v1; skip its definition
                    continue
                eq = stmt.index("=") if "=" in stmt else -1
                if eq < 2:
                    continue
                num = stmt[eq + 1]
                if not num.isdigit():
                    continue
                fname = stmt[eq - 1]
                ftype = "".join(stmt[: eq - 1])
                fields[fname] = int(num)
                types[fname] = ftype
            out["messages"][name] = fields
            out["field_types"][name] = types
            out["reserved"][name] = reserved
            out["reserved_names"][name] = reserved_names
        else:
            i += 1
    return out


def render_lock(parsed: dict) -> str:
    lines = []
    if parsed["package"]:
        lines.append(f"package {parsed['package']}")
    for enum, values in sorted(parsed["enums"].items()):
        lines.append(f"enum {enum}")
        for name, value in sorted(values.items(), key=lambda kv: kv[1]):
            lines.append(f"  {name} {value}")
    for msg in sorted(parsed["messages"]):
        lines.append(f"message {msg}")
        for fname, num in sorted(parsed["messages"][msg].items(), key=lambda kv: kv[1]):
            lines.append(f"  {fname} {parsed['field_types'][msg][fname]} {num}")
        for num in sorted(parsed["reserved"][msg]):
            lines.append(f"  reserved-number {num}")
        for name in sorted(parsed["reserved_names"][msg]):
            lines.append(f"  reserved-name {name}")
    return "\n".join(lines) + "\n"


def parse_lock(text: str) -> dict:
    out = {"enums": {}, "messages": {}, "field_types": {}, "reserved": {}}
    cur_kind, cur_name = None, None
    for raw in text.splitlines():
        if not raw.strip() or raw.strip().startswith("#"):
            continue
        indented = raw.startswith("  ")
        line = raw.strip()
        if not indented:
            if line.startswith("enum "):
                cur_kind, cur_name = "enum", line.split()[1]
                out["enums"].setdefault(cur_name, {})
            elif line.startswith("message "):
                cur_kind, cur_name = "message", line.split()[1]
                out["messages"].setdefault(cur_name, {})
                out["field_types"].setdefault(cur_name, {})
                out["reserved"].setdefault(cur_name, set())
            else:
                cur_kind, cur_name = None, None
            continue
        if line.startswith("reserved-number "):
            out["reserved"][cur_name].add(int(line.split()[1]))
        elif line.startswith("reserved-name "):
            pass
        elif cur_kind == "enum":
            name, value = line.split()
            out["enums"][cur_name][name] = int(value)
        elif cur_kind == "message":
            fname, ftype, num = line.split()
            out["messages"][cur_name][fname] = int(num)
            out["field_types"][cur_name][fname] = ftype
    return out


def check_one(proto: Path, lock: Path) -> list[str]:
    name = proto.name
    cur = parse_proto(proto.read_text())
    old = parse_lock(lock.read_text())
    problems: list[str] = []

    for ename, old_values in old["enums"].items():
        if ename not in cur["enums"]:
            problems.append(f"{name}: enum {ename} was removed")
            continue
        new_values = cur["enums"][ename]
        by_number = {}
        for n, v in new_values.items():
            by_number.setdefault(v, []).append(n)
        for vname, vnum in old_values.items():
            if vname not in new_values:
                problems.append(f"{name}: enum {ename}.{vname} (= {vnum}) was removed")
            elif new_values[vname] != vnum:
                problems.append(
                    f"{name}: enum {ename}.{vname} changed value {vnum} -> {new_values[vname]}")
            elif len(by_number.get(vnum, [])) > 1 and by_number[vnum] != [vname]:
                # alias is tolerated only for the original name; a new alias could
                # silently change decoding, so flag it for explicit review.
                problems.append(
                    f"{name}: enum {ename} value {vnum} reused by {by_number[vnum]}")
        for n, v in new_values.items():
            if n not in old_values and v in old_values.values():
                problems.append(f"{name}: enum {ename}.{n} reuses retired value {v}")

    for mname, old_fields in old["messages"].items():
        if mname not in cur["messages"]:
            problems.append(f"{name}: message {mname} was removed")
            continue
        new_fields = cur["messages"][mname]
        new_types = cur["field_types"][mname]
        reserved = cur["reserved"].get(mname, set())
        by_number = {num: fname for fname, num in new_fields.items()}
        for fname, fnum in old_fields.items():
            if fname not in new_fields:
                if fnum not in reserved:
                    problems.append(
                        f"{name}: field {mname}.{fname} (= {fnum}) was removed without reserving {fnum}")
                continue
            if new_fields[fname] != fnum:
                problems.append(
                    f"{name}: field {mname}.{fname} changed number {fnum} -> {new_fields[fname]}")
            old_type = old["field_types"][mname][fname]
            if new_types[fname] != old_type:
                problems.append(
                    f"{name}: field {mname}.{fname} changed type {old_type} -> {new_types[fname]}")
        for fname, fnum in new_fields.items():
            if fname not in old_fields and fnum in old_fields.values():
                problems.append(
                    f"{name}: field {mname}.{fname} reuses retired number {fnum}")
        for fname, fnum in new_fields.items():
            if fname not in old_fields and fnum in reserved:
                problems.append(f"{name}: field {mname}.{fname} uses reserved number {fnum}")
    return problems


_SELF_BASE = """syntax = "proto3";
package uvpp.v1;

enum Mode {
  MODE_UNSPECIFIED = 0;
  MODE_A = 1;
  MODE_B = 2;
}

message Thing {
  uint32 id = 1;
  string name = 2;
  reserved 9;
  reserved "old";
}
"""


def selftest() -> int:
    """Negative cases for the frozen check itself (PLAN-PROTOBUF §7.2).

    Each case mutates a known-good schema/lock pair and asserts the check
    reports it; a silent regression in this script would let a breaking wire
    change through CI.
    """
    import tempfile

    base = parse_proto(_SELF_BASE)
    lock_text = render_lock(base)

    cases = {
        "field_removed_without_reserve": (
            "message Thing {\n  string name = 2;\n  reserved 9;\n  reserved \"old\";\n}\n",
            "was removed without reserving"),
        "field_removed_after_reserve_is_ok": (
            "message Thing {\n  string name = 2;\n  reserved 1;\n  reserved 9;\n  reserved \"old\";\n}\n",
            None),
        "field_type_changed": (
            "message Thing {\n  uint64 id = 1;\n  string name = 2;\n  reserved 9;\n  reserved \"old\";\n}\n",
            "changed type"),
        "field_number_changed": (
            "message Thing {\n  uint32 id = 3;\n  string name = 2;\n  reserved 9;\n  reserved \"old\";\n}\n",
            "changed number"),
        "retired_number_reused": (
            "message Thing {\n  uint32 id = 1;\n  string name = 2;\n  string other = 9;\n"
            "  reserved 9;\n  reserved \"old\";\n}\n",
            "uses reserved number"),
        "enum_value_removed": (
            "enum Mode {\n  MODE_UNSPECIFIED = 0;\n  MODE_A = 1;\n}\n",
            "was removed"),
        "enum_value_renamed": (
            "enum Mode {\n  MODE_UNSPECIFIED = 0;\n  MODE_A = 1;\n  MODE_C = 2;\n}\n",
            "was removed"),
        "enum_value_renumbered": (
            "enum Mode {\n  MODE_UNSPECIFIED = 0;\n  MODE_A = 1;\n  MODE_B = 5;\n}\n",
            "changed value"),
        "enum_retired_value_reused": (
            "enum Mode {\n  MODE_UNSPECIFIED = 0;\n  MODE_A = 1;\n  MODE_B = 2;\n  MODE_C = 2;\n}\n",
            "reuses retired value"),
        "message_removed": (
            "",
            "message Thing was removed"),
        "additive_field_is_ok": (
            "message Thing {\n  uint32 id = 1;\n  string name = 2;\n  bool flag = 3;\n"
            "  reserved 9;\n  reserved \"old\";\n}\n",
            None),
    }

    # 把"enum Mode"与"message Thing"两段拼回一个完整 schema：case 只替换它要动的那一段。
    head = _SELF_BASE[: _SELF_BASE.index("enum Mode")]
    enum_and_msg = _SELF_BASE[_SELF_BASE.index("enum Mode"):]

    failures: list[str] = []
    for name, (replacement, expect) in cases.items():
        # 替换 enum Mode 时，message Thing 保持原样；反之亦然。
        if "enum Mode" in replacement or replacement.strip() == "":
            text = head + replacement + ("\nmessage Thing {\n  uint32 id = 1;\n  string name = 2;\n"
                                        "  reserved 9;\n  reserved \"old\";\n}\n" if replacement.strip() else "")
        elif "message Thing" in replacement:
            text = head + enum_and_msg[: enum_and_msg.index("message Thing")] + replacement
        else:
            text = replacement
        with tempfile.TemporaryDirectory() as tmp:
            proto = Path(tmp) / "self.proto"
            lock = Path(tmp) / "self.lock"
            proto.write_text(text)
            lock.write_text(lock_text)
            problems = check_one(proto, lock)
        hit = expect is None and not problems
        if expect is not None:
            hit = any(expect in p for p in problems)
        if not hit:
            failures.append(f"selftest {name}: expected {expect!r}, got {problems}")

    if failures:
        print(f"proto frozen selftest: {len(failures)} broken")
        for f in failures:
            print("  " + f)
        return 1
    print(f"proto frozen selftest: OK ({len(cases)} case(s))")
    return 0


# Schema roots that carry a frozen wire contract:
#   * proto/uvpp/v1/*.proto        — 统一控制面协议层（PLAN-PROTOBUF）
#   * proto/signaling/v1/*.proto   — 信令对外协议（PLAN-SIGNALING §14 L1）
#   * proto/tenant/v1/*.proto      — 租户协议层（PLAN-SIGNALING §14 L1）
SCHEMA_DIRS = (
    PROTO_DIR / "uvpp" / "v1",
    PROTO_DIR / "signaling" / "v1",
    PROTO_DIR / "tenant" / "v1",
)


def schema_files() -> list[Path]:
    out: list[Path] = []
    for d in SCHEMA_DIRS:
        out.extend(sorted(d.glob("*.proto")))
    return out


def lock_path_for(proto: Path) -> Path:
    """uvpp/v1 keeps its historical flat `proto/lock/<stem>.lock` names; the
    signaling/tenant roots use the path prefix so `signaling.proto` in two
    different packages can never collide (signaling_v1_signaling.lock)."""
    rel = proto.relative_to(PROTO_DIR)
    if rel.parts[:2] == ("uvpp", "v1"):
        return LOCK_DIR / f"{proto.stem}.lock"
    flat = "_".join(rel.parts).removesuffix(".proto")
    return LOCK_DIR / f"{flat}.lock"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--write", action="store_true", help="regenerate proto/lock/*.lock")
    ap.add_argument("--selftest", action="store_true",
                    help="run the negative cases that prove this check catches breaking changes")
    args = ap.parse_args()
    if args.selftest:
        return selftest()

    protos = schema_files()
    if not protos:
        print("proto froze check: no proto schema files found")
        return 1
    if args.write:
        LOCK_DIR.mkdir(parents=True, exist_ok=True)
        for proto in protos:
            lock = lock_path_for(proto)
            lock.write_text(render_lock(parse_proto(proto.read_text())))
            print(f"wrote {lock.relative_to(ROOT)}")
        return 0

    problems: list[str] = []
    for proto in protos:
        lock = lock_path_for(proto)
        if not lock.is_file():
            problems.append(f"proto/{proto.relative_to(PROTO_DIR)}: lock file "
                            f"{lock.relative_to(ROOT)} is missing (run with --write and commit it)")
            continue
        problems += check_one(proto, lock)
    if problems:
        print(f"proto frozen check: {len(problems)} violation(s)")
        for p in problems:
            print("  " + p)
        return 1
    print(f"proto frozen check: OK ({len(protos)} schema file(s) match proto/lock)")
    return 0


if __name__ == "__main__":
    sys.exit(main())