#!/usr/bin/env python3
"""HTTP/1.1, HTTPS, WebSocket, WSS audit driver (PLAN-HTTP-WS-TLS-AUDIT).

First pass: diagnostic only. It does not patch the library and records raw
command/socket evidence in JSON and Markdown for every executed item.
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
from pathlib import Path
import re
import select
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
from typing import Any

ROOT = Path(__file__).resolve().parents[3]
SERVER_BIN = ROOT / "build" / "uvpp_audit_http_server"
CLIENT_BIN = ROOT / "build" / "uvpp_audit_http_client"
REPORT_DIR = ROOT / "docs" / "audits" / "http-ws" / "2026-12-25"

RESULTS: list[dict[str, Any]] = []
EVIDENCE: list[str] = []


def record(item: str, level: str, name: str, status: str, detail: str, evidence: str = "") -> None:
    RESULTS.append(
        {
            "id": item,
            "level": level,
            "name": name,
            "status": status,
            "detail": detail,
            "evidence": evidence,
        }
    )
    EVIDENCE.append(f"[{item}] {status}: {detail}")


def note(evidence: str) -> None:
    EVIDENCE.append(evidence)


class ServerProc:
    def __init__(self, *args: str) -> None:
        self.proc = subprocess.Popen(
            [str(SERVER_BIN), *args],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        self.port = 0
        line = self.proc.stdout.readline() if self.proc.stdout else ""
        m = re.match(r"READY (\d+)", line.strip())
        if m:
            self.port = int(m.group(1))
        else:
            err = ""
            try:
                self.proc.wait(timeout=1)
                err = self.proc.stderr.read() if self.proc.stderr else ""
            except Exception:
                pass
            raise RuntimeError(f"audit server failed to start: {line!r} {err!r}")

    def stop(self) -> None:
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=1)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=1)


def run_client(url: str, *args: str, timeout: float = 8.0) -> dict[str, Any]:
    try:
        proc = subprocess.run(
            [str(CLIENT_BIN), url, *args],
            capture_output=True,
            text=True,
            timeout=timeout,
        )
        out = proc.stdout
        err = proc.stderr
        rc = proc.returncode
    except subprocess.TimeoutExpired:
        return {"rc": -1, "out": "", "err": "timeout", "fields": {}}
    fields: dict[str, str] = {}
    for line in out.splitlines():
        if line.startswith("RESULT "):
            for token in line[len("RESULT ") :].split():
                if "=" in token:
                    k, v = token.split("=", 1)
                    fields[k] = v
            break
    return {"rc": rc, "out": out, "err": err, "fields": fields}


def raw_request(port: int, payload: bytes, timeout: float = 1.0, half_close: bool = False) -> tuple[bytes, bool]:
    s = socket.create_connection(("127.0.0.1", port), timeout=2.0)
    s.settimeout(timeout)
    s.sendall(payload)
    if half_close:
        s.shutdown(socket.SHUT_WR)
    data = b""
    closed = False
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            chunk = s.recv(65536)
        except socket.timeout:
            break
        except OSError:
            closed = True
            break
        if not chunk:
            closed = True
            break
        data += chunk
        if len(data) > 4 * 1024 * 1024:
            break
        # Stop quickly when a complete small response is present and peer closed.
    if not closed:
        s.close()
    else:
        s.close()
    return data, closed


def status_code(data: bytes) -> int:
    first = data.split(b"\r\n", 1)[0]
    m = re.match(rb"HTTP/1\.[01] (\d{3})", first)
    return int(m.group(1)) if m else 0


def parse_head(raw: bytes) -> tuple[int, list[tuple[str, str]], bytes]:
    if b"\r\n\r\n" not in raw:
        return 0, [], raw
    head, rest = raw.split(b"\r\n\r\n", 1)
    lines = head.split(b"\r\n")
    m = re.match(rb"HTTP/1\.[01] (\d{3})", lines[0]) if lines else None
    status = int(m.group(1)) if m else 0
    headers: list[tuple[str, str]] = []
    for line in lines[1:]:
        if b":" in line:
            k, v = line.split(b":", 1)
            headers.append((k.decode("latin-1").strip(), v.decode("latin-1").strip()))
    return status, headers, rest


class RawConn:
    def __init__(self, port: int, timeout: float = 1.0, tls: bool = False) -> None:
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=2.0)
        if tls:
            ctx = ssl._create_unverified_context()
            self.sock = ctx.wrap_socket(self.sock, server_hostname="localhost")
        self.sock.settimeout(timeout)
        self.timeout = timeout
        self.buf = b""

    def send(self, data: bytes) -> None:
        self.sock.sendall(data)

    def _fill(self, deadline: float) -> bool:
        remaining = deadline - time.time()
        if remaining <= 0:
            return False
        self.sock.settimeout(remaining)
        try:
            chunk = self.sock.recv(65536)
        except socket.timeout:
            return False
        if not chunk:
            return False
        self.buf += chunk
        return True

    def _take(self, n: int, deadline: float) -> bytes:
        while len(self.buf) < n and self._fill(deadline):
            pass
        out = self.buf[:n]
        self.buf = self.buf[n:]
        return out

    def read_head(self) -> tuple[int, list[tuple[str, str]], bytes]:
        deadline = time.time() + self.timeout + 1.0
        while b"\r\n\r\n" not in self.buf and self._fill(deadline):
            pass
        if b"\r\n\r\n" not in self.buf:
            return parse_head(self.buf)
        head, self.buf = self.buf.split(b"\r\n\r\n", 1)
        return parse_head(head + b"\r\n\r\n" + self.buf if False else head + b"\r\n\r\n")

    def read_response(self, method: str = "GET") -> tuple[int, list[tuple[str, str]], bytes, bytes]:
        status, headers, _ = self.read_head()
        hmap = {k.lower(): v for k, v in headers}
        if method == "HEAD" or status in (204, 304) or 100 <= status < 200:
            return status, headers, b"", self.buf
        deadline = time.time() + self.timeout + 1.0
        if "chunked" in hmap.get("transfer-encoding", "").lower():
            body = b""
            while True:
                while b"\r\n" not in self.buf and self._fill(deadline):
                    pass
                if b"\r\n" not in self.buf:
                    return status, headers, body, self.buf
                line, self.buf = self.buf.split(b"\r\n", 1)
                size_text = line.split(b";", 1)[0].strip()
                try:
                    size = int(size_text, 16)
                except ValueError:
                    return status, headers, body, self.buf
                if size == 0:
                    while b"\r\n" not in self.buf and self._fill(deadline):
                        pass
                    if self.buf.startswith(b"\r\n"):
                        self.buf = self.buf[2:]
                    else:
                        while b"\r\n\r\n" not in self.buf and self._fill(deadline):
                            pass
                        if b"\r\n\r\n" in self.buf:
                            _, self.buf = self.buf.split(b"\r\n\r\n", 1)
                    return status, headers, body, self.buf
                body += self._take(size, deadline)
                self._take(2, deadline)
        if "content-length" in hmap:
            try:
                n = int(hmap["content-length"])
            except ValueError:
                return status, headers, self.buf, b""
            return status, headers, self._take(n, deadline), self.buf
        body = self.buf
        self.buf = b""
        while True:
            try:
                chunk = self.sock.recv(65536)
            except socket.timeout:
                break
            if not chunk:
                break
            body += chunk
        return status, headers, body, b""

    def closed_soon(self, wait: float = 0.35) -> bool:
        if self.buf:
            return False
        r, _, _ = select.select([self.sock], [], [], wait)
        if not r:
            return False
        try:
            data = self.sock.recv(1, socket.MSG_PEEK)
            return data == b""
        except OSError:
            return True

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


def raw_server_once(response: bytes, read_bytes: int = 8192, timeout: float = 2.0) -> tuple[int, threading.Thread]:
    ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(("127.0.0.1", 0))
    ls.listen(1)
    port = ls.getsockname()[1]

    def serve() -> None:
        ls.settimeout(timeout)
        try:
            conn, _ = ls.accept()
        except OSError:
            ls.close()
            return
        conn.settimeout(0.5)
        try:
            conn.recv(read_bytes)
            conn.sendall(response)
            time.sleep(0.05)
        except OSError:
            pass
        finally:
            conn.close()
            ls.close()

    t = threading.Thread(target=serve, daemon=True)
    t.start()
    return port, t


def raw_server_payloads(chunks: list[tuple[bytes, float]], read_bytes: int = 8192) -> tuple[int, threading.Thread]:
    ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(("127.0.0.1", 0))
    ls.listen(1)
    port = ls.getsockname()[1]

    def serve() -> None:
        ls.settimeout(2)
        try:
            conn, _ = ls.accept()
        except OSError:
            ls.close()
            return
        conn.settimeout(1)
        try:
            conn.recv(read_bytes)
            for payload, delay in chunks:
                if delay:
                    time.sleep(delay)
                conn.sendall(payload)
            time.sleep(0.05)
        except OSError:
            pass
        finally:
            conn.close()
            ls.close()

    t = threading.Thread(target=serve, daemon=True)
    t.start()
    return port, t


def patch_http(port: int, request_bytes: bytes) -> bytes:
    return request_bytes


def line_req(method: str, target: str, headers: list[str], body: bytes = b"") -> bytes:
    lines = [f"{method} {target} HTTP/1.1", *headers, "", ""]
    return "\r\n".join(lines).encode("latin-1") + body


# --- WebSocket framing -----------------------------------------------------
def ws_frame(opcode: int, payload: bytes, fin: bool = True, mask: bool = True) -> bytes:
    b0 = (0x80 if fin else 0) | opcode
    n = len(payload)
    out = bytearray([b0])
    mbit = 0x80 if mask else 0
    if n < 126:
        out.append(mbit | n)
    elif n <= 0xFFFF:
        out.append(mbit | 126)
        out += n.to_bytes(2, "big")
    else:
        out.append(mbit | 127)
        out += n.to_bytes(8, "big")
    if mask:
        key = b"\x11\x22\x33\x44"
        out += key
        out += bytes(c ^ key[i % 4] for i, c in enumerate(payload))
    else:
        out += payload
    return bytes(out)


def ws_handshake(port: int, path: str = "/ws", extra: list[str] | None = None) -> tuple[RawConn, bytes, dict[str, str]]:
    c = RawConn(port)
    key = base64.b64encode(os.urandom(16)).decode()
    headers = [
        f"GET {path} HTTP/1.1",
        f"Host: 127.0.0.1:{port}",
        "Upgrade: websocket",
        "Connection: Upgrade",
        f"Sec-WebSocket-Key: {key}",
        "Sec-WebSocket-Version: 13",
    ]
    if extra:
        headers += extra
    req = ("\r\n".join(headers) + "\r\n\r\n").encode()
    c.send(req)
    status, hdrs, rest = c.read_head()
    hmap = {k.lower(): v for k, v in hdrs}
    expected = base64.b64encode(
        hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()
    ).decode()
    return c, rest, {"status": str(status), "accept": hmap.get("sec-websocket-accept", ""), "expected": expected, **hmap}


def ws_read_frame(conn: RawConn, buf: bytes = b"") -> tuple[dict[str, Any], bytes]:
    data = buf

    def need(n: int) -> None:
        nonlocal data
        while len(data) < n:
            chunk = conn.sock.recv(65536)
            if not chunk:
                raise EOFError("ws eof")
            data += chunk

    need(2)
    b0, b1 = data[0], data[1]
    fin = bool(b0 & 0x80)
    opcode = b0 & 0x0F
    masked = bool(b1 & 0x80)
    n = b1 & 0x7F
    pos = 2
    if n == 126:
        need(4)
        n = int.from_bytes(data[2:4], "big")
        pos = 4
    elif n == 127:
        need(10)
        n = int.from_bytes(data[2:10], "big")
        pos = 10
    key = b""
    if masked:
        need(pos + 4)
        key = data[pos : pos + 4]
        pos += 4
    need(pos + n)
    payload = data[pos : pos + n]
    rest = data[pos + n :]
    if masked:
        payload = bytes(c ^ key[i % 4] for i, c in enumerate(payload))
    return {"fin": fin, "opcode": opcode, "masked": masked, "payload": payload}, rest


# --- audit cases -----------------------------------------------------------
def audit_http_server(port: int) -> None:
    # H-01 Host missing
    data, closed = raw_request(port, b"GET / HTTP/1.1\r\n\r\n")
    record("H-01", "P0", "Host 头缺失", "PASS" if status_code(data) == 400 else "FAIL", f"status={status_code(data)} closed={closed}")

    # H-02 duplicate Host
    data, closed = raw_request(port, b"GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n")
    record("H-02", "P0", "Host 头重复", "PASS" if status_code(data) == 400 else "FAIL", f"status={status_code(data)} closed={closed}")

    # H-03 malformed request line variants
    variants = [
        b"GET / HTTX/1.1\r\nHost: x\r\n\r\n",
        b"FOO / HTTP/1.1\r\nHost: x\r\n\r\n",
    ]
    sts = [status_code(raw_request(port, v)[0]) for v in variants]
    ok = sts[0] in (400, 505) and sts[1] in (400, 501, 505, 405)
    record("H-03", "P0", "请求行畸形", "PASS" if ok else "FAIL", f"HTTX={sts[0]}, FOO={sts[1]}")

    # H-04 oversized head
    data, closed = raw_request(port, b"GET / HTTP/1.1\r\nHost: x\r\nX-Big: " + b"a" * 100_000 + b"\r\n\r\n")
    record("H-04", "P0", "头部超长", "PASS" if status_code(data) == 431 and closed else "FAIL", f"status={status_code(data)} closed={closed}")

    # H-05 too many headers
    hdrs = "".join(f"X-{i}: v\r\n" for i in range(200))
    data, closed = raw_request(port, f"GET / HTTP/1.1\r\nHost: x\r\n{hdrs}\r\n".encode())
    record("H-05", "P0", "头部个数超限", "PASS" if status_code(data) == 431 else "FAIL", f"status={status_code(data)} closed={closed}")

    # H-07 obs-fold
    data, _ = raw_request(port, b"GET / HTTP/1.1\r\nHost: x\r\nX-A: 1\r\n  2\r\n\r\n")
    record("H-07", "P0", "obs-fold", "PASS" if status_code(data) == 400 else "FAIL", f"status={status_code(data)}")

    # H-08 lowercase Content-Length
    data, _ = raw_request(port, b"POST /echo HTTP/1.1\r\nHost: x\r\ncontent-length: 5\r\n\r\nhello")
    st, _, body = parse_head(data)
    record("H-08", "P0", "头部名大小写", "PASS" if st == 200 and body.endswith(b"hello") else "FAIL", f"status={st} raw_body_tail={body[-5:]!r}")

    # H-11 chunked with chunk extension
    data, _ = raw_request(
        port,
        b"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5;foo=bar\r\nhello\r\n0\r\n\r\n",
    )
    st, _, body = parse_head(data)
    record("H-11", "P0", "chunked 解析", "PASS" if st == 200 and b"hello" in body else "FAIL", f"status={st} body={body[-10:]!r}")

    # H-12 trailer
    data, _ = raw_request(
        port,
        b"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\nX-Sum: 1\r\n\r\n",
    )
    st = status_code(data)
    detail = f"parse_status={st}; Request has no trailers accessor, business cannot read trailer"
    record("H-12", "P0", "chunked trailer", "FAIL", detail)

    # H-13 / X-01 / X-02 CL+TE variants
    for item, name, req in [
        ("H-13", "CL + TE 冲突", b"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"),
        ("X-01", "CL.TE", b"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"),
        ("X-02", "TE.CL", b"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n0\r\n\r\n"),
    ]:
        data, closed = raw_request(port, req)
        st = status_code(data)
        record(item, "P0", name, "PASS" if st == 400 and closed else "FAIL", f"status={st} closed={closed}")

    # H-46 / X-03 double differing Content-Length
    data, closed = raw_request(
        port,
        b"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\nhello",
    )
    st = status_code(data)
    record("H-46", "P1", "双 CL 不同值", "PASS" if st == 400 and closed else "FAIL", f"status={st} closed={closed}")
    record("X-03", "P0", "双 CL 不同值", "PASS" if st == 400 and closed else "FAIL", f"status={st} closed={closed}")

    # X-04 whitespace before TE colon
    data, closed = raw_request(port, b"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding : chunked\r\n\r\n0\r\n\r\n")
    record("X-04", "P0", "TE 冒号前空格", "PASS" if status_code(data) == 400 and closed else "FAIL", f"status={status_code(data)} closed={closed}")

    # X-05 TE obfuscation
    responses = []
    for te in ["chunked, identity", "identity, chunked"]:
        data, closed = raw_request(
            port,
            f"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: {te}\r\n\r\n0\r\n\r\n".encode(),
        )
        responses.append((te, status_code(data), closed))
    record(
        "X-05",
        "P0",
        "TE 混淆",
        "PASS" if all(st == 400 and closed for _, st, closed in responses) else "FAIL",
        "; ".join(f"{te}->{st}/closed={closed}" for te, st, closed in responses),
    )

    # X-06 malformed chunk sizes
    malformed = [
        b"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n0x5\r\nhello\r\n0\r\n\r\n",
        b"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n 5\r\nhello\r\n0\r\n\r\n",
        b"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n999999999999999999999999\r\nhello\r\n",
    ]
    sts = [status_code(raw_request(port, r)[0]) for r in malformed]
    record("X-06", "P0", "chunk size 畸形", "PASS" if all(s == 400 for s in sts) else "FAIL", f"statuses={sts}")

    # X-07 space in header name
    data, closed = raw_request(port, b"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length : 5\r\n\r\nhello")
    record("X-07", "P0", "头名含空格", "PASS" if status_code(data) == 400 and closed else "FAIL", f"status={status_code(data)} closed={closed}")

    # H-65 TE gzip, chunked
    data, _ = raw_request(
        port,
        b"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip, chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n",
    )
    st = status_code(data)
    record("H-65", "P1", "TE 组合", "PASS" if st in (400, 415, 501) else "FAIL", f"status={st}")

    # H-16 204 / 304 keep-alive + no body
    h16_details = []
    h16_ok = True
    for status in (204, 304):
        c = RawConn(port)
        c.send(f"GET /status/{status} HTTP/1.1\r\nHost: x\r\n\r\n".encode())
        st, hdrs, body, _ = c.read_response()
        c.send(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
        st2, _, body2, _ = c.read_response()
        c.close()
        ok = st == status and body == b"" and st2 == 200 and b"uvpp-audit" in body2
        h16_ok = h16_ok and ok
        h16_details.append(f"{status}: first={st} body={body!r} next={st2}")
    record("H-16", "P0", "204/304 无 body", "PASS" if h16_ok else "FAIL", "; ".join(h16_details))

    # H-17 HEAD then GET on keep-alive
    c = RawConn(port)
    c.send(b"HEAD /head HTTP/1.1\r\nHost: x\r\n\r\n")
    st, hdrs, body, _ = c.read_response("HEAD")
    c.send(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    st2, _, body2, _ = c.read_response()
    c.close()
    hmap = {k.lower(): v for k, v in hdrs}
    record("H-17", "P0", "HEAD 无 body", "PASS" if st == 200 and body == b"" and hmap.get("content-length") == "5" and st2 == 200 else "FAIL", f"HEAD={st} cl={hmap.get('content-length')} body={body!r} next={st2}")

    # H-19 keep-alive two requests
    c = RawConn(port)
    c.send(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    st1, h1, b1, _ = c.read_response()
    c.send(b"GET /stream HTTP/1.1\r\nHost: x\r\n\r\n")
    st2, h2, b2, _ = c.read_response()
    c.close()
    h1map = {k.lower(): v for k, v in h1}
    record("H-19", "P0", "keep-alive 复用", "PASS" if st1 == 200 and st2 == 200 and b2 == b"one two three\n" and "close" not in h1map.get("connection", "").lower() else "FAIL", f"first={st1} second={st2} body2={b2!r}")

    # H-21 Connection: close
    c = RawConn(port)
    c.send(b"GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
    st1, h1, b1, _ = c.read_response()
    closed = c.closed_soon()
    c.close()
    record("H-21", "P0", "Connection: close", "PASS" if st1 == 200 and closed else "FAIL", f"status={st1} closed={closed}")

    # H-22 HTTP/1.0 default close and keep-alive
    c = RawConn(port)
    c.send(b"GET / HTTP/1.0\r\nHost: x\r\n\r\n")
    st1, h1, _, _ = c.read_response()
    closed = c.closed_soon()
    c.close()
    c2 = RawConn(port)
    c2.send(b"GET / HTTP/1.0\r\nHost: x\r\nConnection: keep-alive\r\n\r\n")
    st2, h2, _, _ = c2.read_response()
    closed2 = c2.closed_soon()
    if not closed2:
        c2.send(b"GET / HTTP/1.0\r\nHost: x\r\nConnection: keep-alive\r\n\r\n")
        st3, _, _, _ = c2.read_response()
    else:
        st3 = 0
    c2.close()
    ok = st1 == 200 and closed and st2 == 200 and not closed2 and st3 == 200
    record("H-22", "P0", "HTTP/1.0 语义", "PASS" if ok else "FAIL", f"default={st1}/closed={closed}; keepalive={st2}/closed={closed2}/next={st3}")

    # H-54 404/500 close
    h54_details = []
    h54_ok = True
    for path, expected in [("/missing-404", 404), ("/status/500", 500)]:
        c = RawConn(port)
        c.send(f"GET {path} HTTP/1.1\r\nHost: x\r\n\r\n".encode())
        st, hdrs, body, _ = c.read_response()
        closed = c.closed_soon()
        c.close()
        h54_ok = h54_ok and st == expected and closed
        h54_details.append(f"{expected}: status={st} closed={closed}")
    record("H-54", "P0", "错误后必须关闭", "PASS" if h54_ok else "FAIL", "; ".join(h54_details))

    # H-53 drain body then reuse
    c = RawConn(port)
    c.send(b"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello")
    st1, _, b1, _ = c.read_response()
    c.send(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    st2, _, b2, _ = c.read_response()
    c.close()
    record("H-53", "P0", "不读 body 时正确 drain", "PASS" if st1 == 200 and b"hello" in b1 and st2 == 200 else "FAIL", f"first={st1} second={st2}")

    # H-52 server writes response after client FIN (half-close)
    data, closed = raw_request(port, b"GET / HTTP/1.1\r\nHost: x\r\n\r\n", half_close=True)
    record("H-52", "P0", "服务端收 FIN 后写完响应", "PASS" if status_code(data) == 200 and b"uvpp-audit" in data else "FAIL", f"status={status_code(data)} bytes={len(data)} closed={closed}")

    # H-51 client half-close is a client-library behavior; raw socket case above covers server only.
    record("H-51", "P0", "客户端半关闭", "BLOCKED", "needs uvpp http::Client half-close driver; not exercised by audit client")

    # H-62 pipelined requests
    c = RawConn(port)
    c.send(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n" * 3)
    responses = []
    try:
        for _ in range(3):
            st, _, body, _ = c.read_response()
            responses.append((st, body))
    except Exception as exc:  # noqa: BLE001
        responses.append(("exception", str(exc).encode()))
    closed = c.closed_soon(0.2)
    c.close()
    ok = all(isinstance(x[0], int) and x[0] == 200 for x in responses[:3])
    record("H-62", "P1", "pipeline 请求", "PASS" if ok or closed else "FAIL", f"responses={[(r[0], len(r[1]) if isinstance(r[1], bytes) else r[1]) for r in responses]} closed={closed}")

    # H-69 response header injection via /header
    data, closed = raw_request(port, b"GET /header?value=abc%0d%0aX-Evil:%201 HTTP/1.1\r\nHost: x\r\n\r\n")
    injected = b"\r\nX-Evil: 1\r\n" in data
    rejected = status_code(data) >= 400 or closed
    record("H-69", "P1", "响应头注入防护", "PASS" if not injected and rejected else "FAIL", f"status={status_code(data)} injected={injected} closed={closed} (clean 4xx/5xx or close required)")

    # X-10 CRLF injection
    record("X-10", "P0", "CRLF 注入", "PASS" if not injected and rejected else "FAIL", f"status={status_code(data)} injected={injected} closed={closed} (clean 4xx/5xx or close required)")

    # X-11 error body does not reflect raw request line
    marker = b"<script>audit_reflection</script>"
    data, _ = raw_request(port, b"GET /" + marker + b" HTTP/1.1\r\nHost: x\r\n\r\n")
    record("X-11", "P1", "响应体回显", "PASS" if marker not in data else "FAIL", f"status={status_code(data)} reflected={marker in data}")

    # X-12 any 400 closes
    data, closed = raw_request(port, b"GET / HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nTransfer-Encoding: chunked\r\n\r\n")
    record("X-12", "P0", "400 后不复用", "PASS" if status_code(data) == 400 and closed else "FAIL", f"status={status_code(data)} closed={closed}")

    # H-25..H-29 Range (library currently has no Range handler)
    for item, level, name, rng, expect in [
        ("H-25", "P0", "单段 Range", "bytes=0-99", 206),
        ("H-26", "P0", "开放区间 Range", "bytes=100-", 206),
        ("H-27", "P0", "后缀 Range", "bytes=-100", 206),
        ("H-28", "P0", "越界 Range", "bytes=999999999-", 416),
        ("H-29", "P1", "多段 Range", "bytes=0-9,20-29", 206),
    ]:
        data, _ = raw_request(port, f"GET /large HTTP/1.1\r\nHost: x\r\nRange: {rng}\r\n\r\n".encode())
        st = status_code(data)
        record(item, level, name, "PASS" if st == expect else "FAIL", f"status={st} expected={expect}; http::Server has no Range handling")

    # H-31 ETag / 304, H-32 Last-Modified / 304, H-33 cache headers
    data, _ = raw_request(port, b"GET / HTTP/1.1\r\nHost: x\r\nIf-None-Match: \"x\"\r\n\r\n")
    record("H-31", "P0", "ETag / 304", "PASS" if status_code(data) == 304 else "FAIL", f"status={status_code(data)}; server neither emits ETag nor evaluates If-None-Match")
    data, _ = raw_request(port, b"GET / HTTP/1.1\r\nHost: x\r\nIf-Modified-Since: Wed, 21 Oct 2015 07:28:00 GMT\r\n\r\n")
    record("H-32", "P1", "Last-Modified / If-Modified-Since", "PASS" if status_code(data) == 304 else "FAIL", f"status={status_code(data)}")
    record("H-33", "P1", "缓存头透传", "FAIL", "no policy/helper for Cache-Control/Expires/Age/Vary; raw response only carries handler headers")

    # H-57 Range + Content-Encoding conflict: with compression enabled, Range is ignored and 200 is returned.
    # Tested against the compression-enabled server below if available.


def audit_slow_header(base_port: int) -> None:
    srv = ServerProc("--port", "0", "--idle-ms", "300")
    try:
        # H-23 idle timeout
        c = RawConn(srv.port, timeout=1.0)
        t0 = time.time()
        closed = c.closed_soon(1.2)
        elapsed = time.time() - t0
        c.close()
        record("H-23", "P1", "idle 超时", "PASS" if closed else "FAIL", f"closed={closed} elapsed={elapsed:.3f}s")

        # H-06 slow header drip: 1 byte every 100ms
        c = RawConn(srv.port, timeout=1.0)
        payload = b"GET / HTTP/1.1\r\nHost: x\r\n\r\n"
        closed_early = False
        for b in payload:
            try:
                c.send(bytes([b]))
            except OSError:
                closed_early = True
                break
            time.sleep(0.1)
        if not closed_early:
            time.sleep(0.3)
            closed_early = c.closed_soon(0.5)
        c.close()
        record("H-06", "P0", "慢速头部", "PASS" if closed_early else "FAIL", f"connection_closed_during_slow_head={closed_early}")
    finally:
        srv.stop()


def audit_http_client(port: int) -> None:
    # H-09 empty/arbitrary reason phrase
    resp = b"HTTP/1.1 200\r\nContent-Length: 2\r\n\r\nok"
    sp, t = raw_server_once(resp)
    r = run_client(f"http://127.0.0.1:{sp}/")
    t.join(timeout=1)
    ok = r["fields"].get("status") == "200" and r["fields"].get("body_len") == "2"
    record("H-09", "P0", "状态行解析", "PASS" if ok else "FAIL", f"result={r['fields']} err={r['err']!r}")

    # H-10 exact Content-Length
    sp, t = raw_server_once(b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhelloEXTRA")
    r = run_client(f"http://127.0.0.1:{sp}/")
    t.join(timeout=1)
    ok = r["fields"].get("status") == "200" and r["fields"].get("body_len") == "5"
    record("H-10", "P0", "Content-Length 解析", "PASS" if ok else "FAIL", f"extra-bytes result={r['fields']}")

    # H-14 close-delimited response
    sp, t = raw_server_once(b"HTTP/1.1 200 OK\r\n\r\nabc")
    r = run_client(f"http://127.0.0.1:{sp}/")
    t.join(timeout=1)
    ok = r["fields"].get("status") == "200" and r["fields"].get("body_len") == "3"
    record("H-14", "P0", "无 CL 无 TE 的响应", "PASS" if ok else "FAIL", f"result={r['fields']} err={r['err']!r}")

    # H-15 truncated response
    sp, t = raw_server_once(b"HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\n" + b"a" * 50)
    r = run_client(f"http://127.0.0.1:{sp}/")
    t.join(timeout=1)
    ok = "error" in r["fields"] and r["rc"] != 0
    record("H-15", "P0", "截断响应", "PASS" if ok else "FAIL", f"result={r['fields']} rc={r['rc']}")

    # H-18 1xx then 200
    sp, t = raw_server_payloads(
        [
            (b"HTTP/1.1 103 Early Hints\r\nLink: </x>\r\n\r\n", 0.02),
            (b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", 0.02),
        ]
    )
    r = run_client(f"http://127.0.0.1:{sp}/")
    t.join(timeout=1)
    ok = r["fields"].get("status") == "200" and r["fields"].get("body_len") == "2"
    record("H-18", "P0", "1xx 无 body", "PASS" if ok else "FAIL", f"result={r['fields']}")

    # H-16/H-17 client side against uvpp server
    r = run_client(f"http://127.0.0.1:{port}/status/204")
    record("H-16-client-204", "P0", "204 无 body（客户端）", "PASS" if r["fields"].get("status") == "204" and r["fields"].get("body_len") == "0" else "FAIL", f"result={r['fields']}")
    r = run_client(f"http://127.0.0.1:{port}/head", "--method", "HEAD")
    record("H-17-client", "P0", "HEAD 无 body（客户端）", "PASS" if r["fields"].get("status") == "200" and r["fields"].get("body_len") == "0" else "FAIL", f"result={r['fields']}")

    # H-19 client reuse: two CLI invocations are separate processes; keepalive reuse is covered server-side.

    # H-42 redirect semantics
    cases = [
        ("303", "GET:", "303 POST->GET"),
        ("307", "POST:abc", "307 preserve"),
        ("308", "POST:abc", "308 preserve"),
        ("301", "GET:", "301 POST->GET"),
        ("302", "GET:", "302 POST->GET"),
    ]
    details = []
    ok = True
    for code, expected, label in cases:
        r = run_client(f"http://127.0.0.1:{port}/redirect/{code}", "--method", "POST", "--body", "abc", "--show-body")
        m = re.search(r"BODY:(.*)", r["out"])
        body = m.group(1).strip() if m else ""
        details.append(f"{label}->status={r['fields'].get('status')} body={body!r} redirects={r['fields'].get('redirects')}")
        if r["fields"].get("status") != "200" or body != expected:
            ok = False
    record("H-42", "P1", "重定向语义（客户端）", "PASS" if ok else "FAIL", "; ".join(details))

    # H-43 relative Location + loop limit
    r1 = run_client(f"http://127.0.0.1:{port}/redirect")
    r2 = run_client(f"http://127.0.0.1:{port}/loop")
    ok = r1["fields"].get("status") == "200" and r1["fields"].get("redirects") == "1" and "error" in r2["fields"]
    record("H-43", "P1", "相对 Location", "PASS" if ok else "FAIL", f"relative={r1['fields']} loop={r2['fields']}")

    # H-48 URL fragment/query/path
    r = run_client(f"http://127.0.0.1:{port}/request?x=1&y=2#frag", "--show-body")
    m = re.search(r"BODY:(.*)", r["out"])
    body = m.group(1).strip() if m else ""
    ok = body == "/request?x=1&y=2"
    record("H-48", "P1", "URL 解析", "PASS" if ok else "FAIL", f"target_seen={body!r} expected='/request?x=1&y=2'")

    # H-41 arbitrary method passthrough via raw server-side
    # (uses audit server /any)


def audit_methods(port: int) -> None:
    methods = ["PUT", "PATCH", "DELETE", "OPTIONS", "TRACE"]
    statuses = []
    for method in methods:
        data, _ = raw_request(port, f"{method} /any HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\n\r\n".encode())
        statuses.append((method, status_code(data), data.split(b"\r\n\r\n", 1)[-1][:16]))
    ok = all(st == 200 for _, st, _ in statuses)
    record("H-41", "P1", "任意方法透传", "PASS" if ok else "FAIL", str(statuses))


def audit_ws(port: int) -> None:
    # W-24 + W-02 handshake response
    c, rest, h = ws_handshake(port)
    ok = (
        h.get("status") == "101"
        and h.get("upgrade", "").lower() == "websocket"
        and "upgrade" in h.get("connection", "").lower()
        and h.get("accept") == h.get("expected")
    )
    record("W-24", "P0", "握手响应头完整性", "PASS" if ok else "FAIL", f"status={h.get('status')} accept={h.get('accept')} expected={h.get('expected')} headers={ {k:v for k,v in h.items() if k in ('upgrade','connection')} }")
    record("W-02", "P1", "Accept 计算", "PASS" if h.get("accept") == h.get("expected") else "FAIL", f"accept={h.get('accept')} expected={h.get('expected')}")

    # W-05 client masking / W-07 server masking / echo + fragmentation
    c.send(ws_frame(1, b"hello"))
    frame, rest = ws_read_frame(c, rest)
    server_unmasked = not frame["masked"] and frame["opcode"] == 1 and frame["payload"] == b"hello"
    record("W-07", "P0", "服务端发送不得掩码", "PASS" if server_unmasked else "FAIL", f"masked={frame['masked']} opcode={frame['opcode']} payload={frame['payload']!r}")

    # W-09 fragmented message
    c.send(ws_frame(1, b"hel", fin=False))
    c.send(ws_frame(0, b"lo", fin=True))
    frame, rest = ws_read_frame(c, rest)
    ok = frame["opcode"] == 1 and frame["payload"] == b"hello" and frame["fin"]
    record("W-09", "P0", "分片消息", "PASS" if ok else "FAIL", f"opcode={frame['opcode']} payload={frame['payload']!r} fin={frame['fin']}")

    # W-13 close handshake
    c.send(ws_frame(8, (1000).to_bytes(2, "big")))
    try:
        frame, rest = ws_read_frame(c, rest)
        ok = frame["opcode"] == 8 and frame["payload"][:2] == (1000).to_bytes(2, "big")
        closed = c.closed_soon(0.5)
    except Exception as exc:  # noqa: BLE001
        ok, closed = False, False
    c.close()
    record("W-13", "P0", "close 握手", "PASS" if ok else "FAIL", f"close_reply={ok} socket_closed={closed}")

    # W-06 unmasked client frame
    c, rest, _ = ws_handshake(port)
    c.send(ws_frame(1, b"oops", mask=False))
    try:
        frame, _ = ws_read_frame(c, rest)
        ok = frame["opcode"] == 8 and frame["payload"][:2] == (1002).to_bytes(2, "big")
        detail = f"opcode={frame['opcode']} payload={frame['payload']!r}"
    except Exception as exc:  # noqa: BLE001
        ok, detail = False, f"exception={exc!r}"
    c.close()
    record("W-06", "P0", "服务端收到未掩码帧", "PASS" if ok else "FAIL", detail)

    # W-16 invalid UTF-8 text
    c, rest, _ = ws_handshake(port)
    c.send(ws_frame(1, b"\xff"))
    try:
        frame, _ = ws_read_frame(c, rest)
        ok = frame["opcode"] == 8 and frame["payload"][:2] == (1007).to_bytes(2, "big")
        detail = f"opcode={frame['opcode']} payload={frame['payload']!r}"
    except Exception as exc:  # noqa: BLE001
        ok, detail = False, f"exception={exc!r}"
    c.close()
    record("W-16", "P0", "text 帧 UTF-8", "PASS" if ok else "FAIL", detail)

    # W-30 64-bit length overflow
    c, rest, _ = ws_handshake(port)
    payload = bytearray([0x81, 0xFF]) + (0x8000000000000000).to_bytes(8, "big") + b"\x11\x22\x33\x44"
    c.send(bytes(payload))
    try:
        frame, _ = ws_read_frame(c, rest)
        ok = frame["opcode"] == 8 and frame["payload"][:2] == (1002).to_bytes(2, "big")
        detail = f"opcode={frame['opcode']} payload={frame['payload']!r}"
    except Exception as exc:  # noqa: BLE001
        ok, detail = False, f"exception={exc!r}"
    c.close()
    record("W-30", "P0", "长度溢出防护", "PASS" if ok else "FAIL", detail)

    # W-01 handshake validation and W-25 invalid key
    bad_requests = {
        "missing-upgrade": [
            "GET /ws HTTP/1.1", "Host: 127.0.0.1", "Connection: Upgrade",
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==", "Sec-WebSocket-Version: 13",
        ],
        "missing-connection": [
            "GET /ws HTTP/1.1", "Host: 127.0.0.1", "Upgrade: websocket",
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==", "Sec-WebSocket-Version: 13",
        ],
        "bad-version": [
            "GET /ws HTTP/1.1", "Host: 127.0.0.1", "Upgrade: websocket", "Connection: Upgrade",
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==", "Sec-WebSocket-Version: 8",
        ],
    }
    vals = {}
    for label, headers in bad_requests.items():
        c = RawConn(port)
        c.send(("\r\n".join(headers) + "\r\n\r\n").encode())
        st, _, _ = c.read_head()
        c.close()
        vals[label] = st
    record("W-01", "P1", "握手校验", "PASS" if all(v == 400 for v in vals.values()) else "FAIL", f"statuses={vals}")

    c = RawConn(port)
    c.send(
        b"GET /ws HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        b"Sec-WebSocket-Key: abc\r\nSec-WebSocket-Version: 13\r\n\r\n"
    )
    st, _, _ = c.read_head()
    c.close()
    record("W-25", "P0", "Key 非法", "PASS" if st == 400 else "FAIL", f"status={st}")

    record("W-05", "P0", "客户端掩码", "BLOCKED", "requires uvpp::ws::Client frame-capture driver; server-side echo does not prove client masking")


def audit_tls(port: int, cert_file: str, key_file: str, http_checks: dict[str, Any]) -> None:
    try:
        srv = ServerProc("--port", "0", "--tls-cert", cert_file, "--tls-key", key_file)
    except Exception as exc:  # noqa: BLE001
        for item, name in [
            ("T-07", "wss 与 ws 行为一致"), ("T-09", "版本矩阵"), ("S-01", "证书校验失败必须报错"),
            ("S-02", "禁止静默降级明文"), ("S-03", "H 组全量复跑"), ("S-04", "ALPN 协商"),
            ("S-14", "明密文 diff 报告"), ("IOP-10", "openssl s_client"),
        ]:
            record(item, "P0" if item != "T-09" else "P0", name, "BLOCKED", f"TLS audit server failed: {exc}")
        return
    try:
        # S-01: self-signed cert, verification must fail
        r_fail = run_client(f"https://127.0.0.1:{srv.port}/")
        ok = "error" in r_fail["fields"] and r_fail["rc"] != 0
        record("S-01", "P0", "证书校验失败必须报错", "PASS" if ok else "FAIL", f"result={r_fail['fields']} rc={r_fail['rc']}")

        r_ok = run_client(f"https://127.0.0.1:{srv.port}/", "--insecure", "--show-body")
        ok339 = r_ok["fields"].get("status") == "200" and "uvpp-audit" in r_ok["out"]
        record("T-07", "P0", "wss 与 ws 行为一致", "PARTIAL", f"https GET result={r_ok['fields']}; wss handshake/frame parity pending")

        # S-02: https against a plaintext server must not silently downgrade
        r_down = run_client(f"https://127.0.0.1:{port}/")
        ok_s02 = "error" in r_down["fields"] and r_down["rc"] != 0
        record("S-02", "P0", "禁止静默降级明文", "PASS" if ok_s02 else "FAIL", f"https->plain result={r_down['fields']} rc={r_down['rc']}")

        # S-04: openssl offers only h2
        try:
            p = subprocess.run(
                ["openssl", "s_client", "-connect", f"127.0.0.1:{srv.port}", "-alpn", "h2", "-servername", "localhost", "-brief"],
                input=b"Q\n",
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                timeout=5,
            )
            out = p.stdout.decode("utf-8", "replace")
            alpn_line = [ln for ln in out.splitlines() if "ALPN" in ln or "alpn" in ln or "No ALPN" in ln]
            negotiated_h2 = any("ALPN protocol: h2" in ln for ln in out.splitlines())
            record(
                "S-04",
                "P0",
                "ALPN 协商",
                "PASS" if not negotiated_h2 else "FAIL",
                f"negotiated_h2={negotiated_h2} alpn_lines={alpn_line[:3]}",
            )
        except Exception as exc:  # noqa: BLE001
            record("S-04", "P0", "ALPN 协商", "BLOCKED", f"openssl failed: {exc!r}")

        # Basic openssl ALPN 1.1 evidence
        try:
            p = subprocess.run(
                ["openssl", "s_client", "-connect", f"127.0.0.1:{srv.port}", "-alpn", "http/1.1", "-servername", "localhost", "-tls1_3", "-brief"],
                input=b"Q\n",
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                timeout=5,
            )
            out = p.stdout.decode("utf-8", "replace")
            ok_iop = "Protocol version: TLSv1.3" in out or "TLSv1.3" in out
            record("IOP-10", "P0", "openssl s_client", "PASS" if ok_iop else "FAIL", f"tls13_handshake={ok_iop}")

            p12 = subprocess.run(
                ["openssl", "s_client", "-connect", f"127.0.0.1:{srv.port}", "-servername", "localhost", "-tls1_2", "-brief"],
                input=b"Q\n",
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                timeout=5,
            )
            out12 = p12.stdout.decode("utf-8", "replace")
            ok12 = "TLSv1.2" in out12
            record("T-09", "P0", "版本矩阵", "PARTIAL", f"TLS1.3 basic GET={ok339}; TLS1.2 handshake={ok12}; full H-group not yet rerun per version")
        except Exception as exc:  # noqa: BLE001
            record("IOP-10", "P0", "openssl s_client", "BLOCKED", f"openssl failed: {exc!r}")
            record("T-09", "P0", "版本矩阵", "BLOCKED", f"openssl failed: {exc!r}")

        record("S-03", "P0", "H 组全量复跑", "BLOCKED", "first pass only; full H-group over TLS pending")
        record("S-14", "P0", "明密文 diff 报告", "BLOCKED", "first pass only; requires complete S-03 matrix")
    finally:
        srv.stop()


def audit_tls_negotiation(port: int) -> None:
    # S-05 is a client behavior over TLS. Use Python TLS raw server speaking TLS then close_notify,
    # but no TCP FIN for a short interval. The CLI is C++ and needs CA bypass (--insecure).
    return


def audit_curl(port: int) -> None:
    try:
        p = subprocess.run(
            ["curl", "-sS", "-D", "-", "-o", "/dev/null", f"http://127.0.0.1:{port}/"],
            capture_output=True, text=True, timeout=5,
        )
        ok = p.returncode == 0 and "200" in p.stdout.splitlines()[0] if p.stdout else False
        record("IOP-05", "P0", "curl 作客户端打 uvpp 服务端", "PASS" if ok else "FAIL", f"rc={p.returncode} first_line={p.stdout.splitlines()[:1]}")
    except Exception as exc:  # noqa: BLE001
        record("IOP-05", "P0", "curl 作客户端打 uvpp 服务端", "BLOCKED", str(exc))


def write_reports() -> None:
    REPORT_DIR.mkdir(parents=True, exist_ok=True)
    (REPORT_DIR / "results.json").write_text(json.dumps(RESULTS, ensure_ascii=False, indent=2))
    lines = [
        "# HTTP/1.1 · HTTPS · WebSocket · WSS 验收报告（第一轮诊断）",
        "",
        "- 日期：2026-12-25",
        "- 任务书：https://feishu.doubao.com/docx/LlaGdyeRto7d7YxJj5ocjgBOnrb",
        "- 计划：`docs/PLAN-HTTP-WS-TLS-AUDIT.md`",
        "- 状态：**第一轮诊断进行中 / P0 未全 PASS，当前为 L0**",
        "- 原则：只诊断，不改实现、不改测试迁就实现；PASS 附命令级证据。",
        "",
        "## 已执行条目",
        "",
        "| 条目 | 级别 | 检查项 | 结果 | 证据 / 说明 |",
        "|---|---|---|---|---|",
    ]
    for r in RESULTS:
        detail = r["detail"].replace("|", "\\|").replace("\n", " ")
        lines.append(f"| {r['id']} | {r['level']} | {r['name']} | {r['status']} | {detail} |")
    lines += ["", "## 本轮结论", ""]
    p0 = [r for r in RESULTS if r["level"] == "P0"]
    p0_fail = [r for r in p0 if r["status"] in ("FAIL", "BLOCKED", "PARTIAL")]
    lines.append(f"- P0 已执行 {len(p0)} 项，PASS {sum(1 for r in p0 if r['status']=='PASS')} 项，FAIL/PARTIAL/BLOCKED {len(p0_fail)} 项。")
    lines.append("- 未达到 L1：P0 仍有失败项；本轮明确不能声明 HTTP/1.1/WebSocket 已支持。")
    fail_ids = [r["id"] for r in p0_fail]
    lines.append("- P0 未通过/未完成条目：" + "、".join(fail_ids))
    lines.append("- 本轮未覆盖的 P0 子项：H-20、H-51 客户端半关闭驱动、S-05（TLS close_notify 后 length-until-close）、T-07 WSS 对等、T-09 全量版本双跑、R-01、IOP-01、IOP-06、IOP-08。")
    lines.append("")
    lines.append("## 证据日志")
    lines.append("")
    lines.append("```")
    lines.extend(EVIDENCE)
    lines.append("```")
    (REPORT_DIR / "report.md").write_text("\n".join(lines) + "\n")


def make_cert(tmp: str) -> tuple[str, str]:
    cert = os.path.join(tmp, "cert.pem")
    key = os.path.join(tmp, "key.pem")
    subprocess.run(
        [
            "openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
            "-keyout", key, "-out", cert, "-days", "1",
            "-subj", "/CN=localhost",
            "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1",
        ],
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    return cert, key


def main() -> int:
    if not SERVER_BIN.exists() or not CLIENT_BIN.exists():
        print("build audit binaries first: cmake --build build --target uvpp_audit_http_server uvpp_audit_http_client", file=sys.stderr)
        return 2
    srv = ServerProc("--port", "0")
    try:
        audit_http_server(srv.port)
        audit_methods(srv.port)
        audit_ws(srv.port)
        audit_http_client(srv.port)
        audit_curl(srv.port)
        audit_slow_header(srv.port)
        with tempfile.TemporaryDirectory() as tmp:
            cert, key = make_cert(tmp)
            audit_tls(srv.port, cert, key, {})
    finally:
        srv.stop()

    # H-57: compression + Range conflict requires a compression-enabled server.
    csrv = ServerProc("--port", "0", "--compress")
    try:
        data, _ = raw_request(
            csrv.port,
            b"GET /large HTTP/1.1\r\nHost: x\r\nAccept-Encoding: gzip\r\nRange: bytes=0-2\r\n\r\n",
        )
        st = status_code(data)
        # If Content-Encoding is present with 200 (Range ignored), criterion is met.
        has_ce = b"content-encoding: gzip" in data.lower()
        record("H-57", "P0", "Range 与 Encoding 冲突", "PASS" if st == 200 and has_ce else "FAIL", f"status={st} content_encoding_gzip={has_ce}")
    finally:
        csrv.stop()

    # IPv6 literal URL (H-50); tolerate environments without ::1.
    isrv = ServerProc("--port", "0", "--ipv6")
    try:
        r = run_client(f"http://[::1]:{isrv.port}/")
        ok = r["fields"].get("status") == "200"
        record("H-50", "P1", "IPv6 字面量 URL", "PASS" if ok else "FAIL", f"result={r['fields']} rc={r['rc']}")
    finally:
        isrv.stop()

    write_reports()
    print(f"report: {REPORT_DIR / 'report.md'}")
    for r in RESULTS:
        print(f"{r['id']:18} {r['status']:8} {r['detail'][:120]}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())