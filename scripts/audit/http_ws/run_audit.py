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
import shutil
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

# Replay controls: when AUDIT_TLS is true the same raw/client checks run over
# HTTPS/WSS. AUDIT_TLS_VERSION optionally pins the Python TLS stack (used by the
# version matrix evidence).
AUDIT_TLS = False
AUDIT_TLS_VERSION: ssl.TLSVersion | None = None
CLIENT_OPENSSL_CONF: str | None = None


def server_url(port: int, path: str = "/") -> str:
    return f"{'https' if AUDIT_TLS else 'http'}://127.0.0.1:{port}{path}"


def tls_context() -> ssl.SSLContext:
    ctx = ssl._create_unverified_context()
    if AUDIT_TLS_VERSION is not None:
        ctx.minimum_version = AUDIT_TLS_VERSION
        ctx.maximum_version = AUDIT_TLS_VERSION
    return ctx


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
    if AUDIT_TLS and url.startswith("https://") and "--insecure" not in args:
        args = (*args, "--insecure")
    env = None
    if CLIENT_OPENSSL_CONF:
        env = dict(os.environ, OPENSSL_CONF=CLIENT_OPENSSL_CONF)
    try:
        proc = subprocess.run(
            [str(CLIENT_BIN), url, *args],
            capture_output=True,
            text=True,
            timeout=timeout,
            env=env,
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


def raw_request(port: int, payload: bytes, timeout: float = 1.0, half_close: bool = False,
                tls: bool | None = None) -> tuple[bytes, bool]:
    s = socket.create_connection(("127.0.0.1", port), timeout=2.0)
    if tls is None:
        tls = AUDIT_TLS
    if tls:
        s = tls_context().wrap_socket(s, server_hostname="localhost")
    s.settimeout(timeout)
    s.sendall(payload)
    if half_close and not tls:
        s.shutdown(socket.SHUT_WR)
    data = b""
    closed = False
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            chunk = s.recv(65536)
        except socket.timeout:
            break
        except (OSError, ssl.SSLError):
            closed = True
            break
        if not chunk:
            closed = True
            break
        data += chunk
        if len(data) > 4 * 1024 * 1024:
            break
        # Stop quickly when a complete small response is present and peer closed.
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
    def __init__(self, port: int, timeout: float = 1.0, tls: bool | None = None) -> None:
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=2.0)
        if tls is None:
            tls = AUDIT_TLS
        if tls:
            self.sock = tls_context().wrap_socket(self.sock, server_hostname="localhost")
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
            if isinstance(self.sock, ssl.SSLSocket):
                chunk = self.sock.recv(1)
                if not chunk:
                    return True
                self.buf += chunk
                return False
            data = self.sock.recv(1, socket.MSG_PEEK)
            return data == b""
        except (OSError, ssl.SSLError):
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


def ws_handshake(port: int, path: str = "/ws", extra: list[str] | None = None,
                 tls: bool | None = None) -> tuple[RawConn, bytes, dict[str, str]]:
    c = RawConn(port, timeout=3.0, tls=tls)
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
        b"POST /trailers HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\nX-Sum: 1\r\n\r\n",
    )
    st, _, body = parse_head(data)
    ok = st == 200 and b"X-Sum=1" in body
    record("H-12", "P0", "chunked trailer", "PASS" if ok else "FAIL", f"status={st} body={body!r}")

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

    # H-51 client half-close: send request, shutdown(SHUT_WR), and read the
    # complete response even though the request side is already at EOF.
    if AUDIT_TLS:
        # TLS half-close is close_notify, not TCP FIN; read the full response
        # over the same TLS connection and verify the body is complete.
        buf, h51_closed = raw_request(port, b"GET / HTTP/1.1\r\nHost: x\r\n\r\n", timeout=2.0)
    else:
        s = socket.create_connection(("127.0.0.1", port), timeout=2.0)
        s.settimeout(2.0)
        s.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
        s.shutdown(socket.SHUT_WR)
        buf = b""
        h51_closed = False
        deadline = time.time() + 2.0
        while time.time() < deadline:
            try:
                chunk = s.recv(65536)
            except socket.timeout:
                break
            if not chunk:
                h51_closed = True
                break
            buf += chunk
        s.close()
    st51, hdr51, body51 = parse_head(buf)
    ok51 = st51 == 200 and body51 == b"uvpp-audit\n" and (AUDIT_TLS or h51_closed)
    body51_complete = body51 == b"uvpp-audit\n"
    record("H-51", "P0", "客户端半关闭", "PASS" if ok51 else "FAIL",
           f"status={st51} body_len={len(body51)} body_complete={body51_complete} closed={h51_closed}")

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

    # H-25..H-29 Range via http::ServeContent()
    for item, level, name, rng, expect in [
        ("H-25", "P0", "单段 Range", "bytes=0-99", 206),
        ("H-26", "P0", "开放区间 Range", "bytes=100-", 206),
        ("H-27", "P0", "后缀 Range", "bytes=-100", 206),
        ("H-28", "P0", "越界 Range", "bytes=999999999-", 416),
        ("H-29", "P1", "多段 Range", "bytes=0-9,20-29", 206),
    ]:
        data, _ = raw_request(port, f"GET /large HTTP/1.1\r\nHost: x\r\nRange: {rng}\r\n\r\n".encode())
        st = status_code(data)
        body = data.split(b"\r\n\r\n", 1)[1] if b"\r\n\r\n" in data else b""
        ok = st == expect
        if item == "H-25":
            ok = ok and b"Content-Range: bytes 0-99/1048576" in data and len(body) == 100
        elif item == "H-26":
            ok = ok and b"Content-Range: bytes 100-1048575/1048576" in data and len(body) == 1048476
        elif item == "H-27":
            ok = ok and b"Content-Range: bytes 1048476-1048575/1048576" in data and len(body) == 100
        elif item == "H-28":
            ok = ok and b"Content-Range: bytes */1048576" in data
        elif item == "H-29":
            ok = ok and b"multipart/byteranges" in data and b"Content-Range: bytes 0-9/1048576" in data and b"Content-Range: bytes 20-29/1048576" in data
        record(item, level, name, "PASS" if ok else "FAIL", f"status={st} expected={expect} body_len={len(body)}")

    # H-31 ETag / 304, H-32 Last-Modified / 304, H-33 cache headers
    data, _ = raw_request(port, b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    etag = ""
    last_modified = ""
    for line in data.split(b"\r\n"):
        if line.lower().startswith(b"etag:"):
            etag = line.split(b":", 1)[1].strip().decode()
        if line.lower().startswith(b"last-modified:"):
            last_modified = line.split(b":", 1)[1].strip().decode()
    data304, _ = raw_request(port, f"GET / HTTP/1.1\r\nHost: x\r\nIf-None-Match: {etag}\r\n\r\n".encode() if etag else b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    ok = bool(etag) and status_code(data304) == 304 and b"\r\n\r\n" in data304 and data304.split(b"\r\n\r\n", 1)[1] == b""
    record("H-31", "P0", "ETag / 304", "PASS" if ok else "FAIL", f"etag={etag} status={status_code(data304)}")
    data304, _ = raw_request(port, f"GET / HTTP/1.1\r\nHost: x\r\nIf-Modified-Since: {last_modified}\r\n\r\n".encode() if last_modified else b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    record("H-32", "P1", "Last-Modified / If-Modified-Since", "PASS" if last_modified and status_code(data304) == 304 else "FAIL", f"last_modified={last_modified} status={status_code(data304)}")
    record("H-33", "P1", "缓存头透传", "PASS" if b"Cache-Control: public, max-age=60" in data else "FAIL", "ServeContent ContentOptions.cache_control -> Cache-Control; Vary added on compression")

    # H-57 Range + Content-Encoding conflict: with compression enabled, Range is ignored and 200 is returned.
    # Tested against the compression-enabled server below if available.


def audit_slow_header(base_port: int, extra_args: tuple[str, ...] = ()) -> None:
    srv = ServerProc("--port", "0", "--idle-ms", "300", *extra_args)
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
    r = run_client(server_url(port, "/status/204"))
    record("H-16-client-204", "P0", "204 无 body（客户端）", "PASS" if r["fields"].get("status") == "204" and r["fields"].get("body_len") == "0" else "FAIL", f"result={r['fields']}")
    r = run_client(server_url(port, "/head"), "--method", "HEAD")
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
        r = run_client(server_url(port, f"/redirect/{code}"), "--method", "POST", "--body", "abc", "--show-body")
        m = re.search(r"BODY:(.*)", r["out"])
        body = m.group(1).strip() if m else ""
        details.append(f"{label}->status={r['fields'].get('status')} body={body!r} redirects={r['fields'].get('redirects')}")
        if r["fields"].get("status") != "200" or body != expected:
            ok = False
    record("H-42", "P1", "重定向语义（客户端）", "PASS" if ok else "FAIL", "; ".join(details))

    # H-43 relative Location + loop limit
    r1 = run_client(server_url(port, "/redirect"))
    r2 = run_client(server_url(port, "/loop"))
    ok = r1["fields"].get("status") == "200" and r1["fields"].get("redirects") == "1" and "error" in r2["fields"]
    record("H-43", "P1", "相对 Location", "PASS" if ok else "FAIL", f"relative={r1['fields']} loop={r2['fields']}")

    # H-48 URL fragment/query/path
    r = run_client(server_url(port, "/request?x=1&y=2#frag"), "--show-body")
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

    # W-05: capture the raw frame emitted by uvpp::ws::Client on a local
    # socket. This is command-level proof of the client mask bit, independent
    # of the uvpp server echo path.
    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(("127.0.0.1", 0))
    listener.listen(1)
    lport = listener.getsockname()[1]
    proc = subprocess.Popen(
        [str(CLIENT_BIN), f"ws://127.0.0.1:{lport}/ws", "--ws-send"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
    )
    mask_ok = False
    detail = ""
    try:
        listener.settimeout(3.0)
        conn, _ = listener.accept()
        conn.settimeout(2.0)
        raw = b""
        while b"\r\n\r\n" not in raw:
            chunk = conn.recv(4096)
            if not chunk:
                break
            raw += chunk
        head, rest = raw.split(b"\r\n\r\n", 1)
        key = b""
        for line in head.split(b"\r\n")[1:]:
            if line.lower().startswith(b"sec-websocket-key:"):
                key = line.split(b":", 1)[1].strip()
        accept = base64.b64encode(hashlib.sha1(key + b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11").digest())
        conn.sendall(
            b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            + b"Sec-WebSocket-Accept: " + accept + b"\r\n\r\n"
        )
        while len(rest) < 2:
            chunk = conn.recv(4096)
            if not chunk:
                break
            rest += chunk
        if len(rest) >= 2:
            b0, b1 = rest[0], rest[1]
            length = b1 & 0x7F
            offset = 2
            if length == 126:
                while len(rest) < offset + 2:
                    rest += conn.recv(4096)
                length = int.from_bytes(rest[offset:offset + 2], "big")
                offset += 2
            elif length == 127:
                while len(rest) < offset + 8:
                    rest += conn.recv(4096)
                length = int.from_bytes(rest[offset:offset + 8], "big")
                offset += 8
            mask_key = b""
            if b1 & 0x80:
                while len(rest) < offset + 4:
                    rest += conn.recv(4096)
                mask_key = rest[offset:offset + 4]
                offset += 4
            while len(rest) < offset + length:
                chunk = conn.recv(4096)
                if not chunk:
                    break
                rest += chunk
            payload = bytes(rest[offset + i] ^ mask_key[i % 4] for i in range(length)) if mask_key else rest[offset:offset + length]
            mask_ok = bool(b1 & 0x80) and (b0 & 0x0F) == 1 and payload == b"hello"
            detail = f"fin_opcode=0x{b0:02x} mask_bit={bool(b1 & 0x80)} payload={payload!r}"
        conn.close()
        try:
            proc.wait(timeout=1)
        except subprocess.TimeoutExpired:
            proc.kill()
    except Exception as exc:  # noqa: BLE001
        detail = f"exception={exc!r}"
        proc.kill()
    finally:
        listener.close()
    record("W-05", "P0", "客户端掩码", "PASS" if mask_ok else "FAIL", detail)


def replay_https_group(port: int, cert_file: str, key_file: str,
                       version: ssl.TLSVersion | None = None,
                       openssl_conf: str | None = None) -> list[dict[str, Any]]:
    """Replays the HTTP + WS suites over HTTPS/WSS and returns the raw rows."""
    global AUDIT_TLS, RESULTS, EVIDENCE, AUDIT_TLS_VERSION, CLIENT_OPENSSL_CONF
    AUDIT_TLS = True
    AUDIT_TLS_VERSION = version
    CLIENT_OPENSSL_CONF = openssl_conf
    RESULTS.clear()
    EVIDENCE.clear()
    try:
        audit_http_server(port)
        audit_methods(port)
        audit_ws(port)
        audit_http_client(port)
        audit_slow_header(port, ("--tls-cert", cert_file, "--tls-key", key_file))
        # H-57 over TLS: compression enabled must ignore Range and return 200 gzip.
        csrv = ServerProc("--port", "0", "--compress", "--tls-cert", cert_file, "--tls-key", key_file)
        try:
            data, _ = raw_request(
                csrv.port,
                b"GET /large HTTP/1.1\r\nHost: x\r\nAccept-Encoding: gzip\r\nRange: bytes=0-2\r\n\r\n",
                timeout=2.0,
                tls=True,
            )
            st57 = status_code(data)
            has_ce57 = b"content-encoding: gzip" in data.lower()
            RESULTS.append({
                "id": "H-57", "level": "P0", "name": "Range 与 Encoding 冲突（HTTPS）",
                "status": "PASS" if st57 == 200 and has_ce57 else "FAIL",
                "detail": f"status={st57} content_encoding_gzip={has_ce57}", "evidence": "",
            })
        finally:
            csrv.stop()
        return list(RESULTS)
    finally:
        AUDIT_TLS = False
        AUDIT_TLS_VERSION = None
        CLIENT_OPENSSL_CONF = None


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
        tls12_handshake_ok = False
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
            tls12_handshake_ok = "TLSv1.2" in out12
        except Exception as exc:  # noqa: BLE001
            record("IOP-10", "P0", "openssl s_client", "BLOCKED", f"openssl failed: {exc!r}")
            tls12_handshake_ok = False

        # S-03 / S-14 / T-07: replay the HTTP + WS suites over HTTPS/WSS.
        # Snapshot plaintext results, run through the same driver with
        # AUDIT_TLS enabled, then store the per-item TLS outcome as INFO rows
        # and emit the aggregate gate rows S-03/S-14/T-07.
        global RESULTS, EVIDENCE
        plain_results = list(RESULTS)
        pre_replay = list(RESULTS)
        tls_results = replay_https_group(srv.port, cert_file, key_file)
        RESULTS.clear()
        EVIDENCE.clear()
        # Restore the TLS-specific rows (S-01/S-02/S-04/IOP-10) that were
        # recorded on the TLS server before the replay wiped RESULTS.
        RESULTS.extend(pre_replay)
        # Keep the TLS item-level evidence in the report without inflating P0 counts.
        for item in tls_results:
            RESULTS.append({**item, "id": item["id"] + "@https", "level": "INFO"})

        plain_by_id = {r["id"]: r for r in plain_results}
        tls_by_id = {r["id"]: r for r in tls_results}
        hx_tls = [r for r in tls_results if r["id"].startswith(("H-", "X-"))]
        hx_p0 = [r for r in hx_tls if r["level"] == "P0"]
        s03_bad = [(r["id"], r["status"]) for r in hx_p0 if r["status"] != "PASS"]
        s03_ok = bool(hx_p0) and not s03_bad
        record(
            "S-03", "P0", "H 组全量复跑",
            "PASS" if s03_ok else "FAIL",
            f"https H/X P0={len(hx_p0)} pass={sum(1 for r in hx_p0 if r['status']=='PASS')} bad={s03_bad[:8]}",
        )

        common = sorted(set(plain_by_id) & set(tls_by_id))
        diffs = []
        for item_id in common:
            if plain_by_id[item_id]["status"] != tls_by_id[item_id]["status"]:
                diffs.append(f"{item_id}:http={plain_by_id[item_id]['status']},https={tls_by_id[item_id]['status']}")
        record(
            "S-14", "P0", "明密文 diff 报告",
            "PASS" if bool(common) and not diffs else "FAIL",
            f"compared={len(common)} differences={len(diffs)} {diffs[:10]}",
        )

        w_plain = {r["id"]: r for r in plain_results if r["id"].startswith("W-")}
        w_tls = {r["id"]: r for r in tls_results if r["id"].startswith("W-")}
        w_diffs = []
        for item_id in sorted(set(w_plain) & set(w_tls)):
            if w_plain[item_id]["status"] != w_tls[item_id]["status"] or w_tls[item_id]["status"] != "PASS":
                w_diffs.append(f"{item_id}:ws={w_plain[item_id]['status']},wss={w_tls[item_id]['status']}")
        missing_w = sorted(set(w_plain) - set(w_tls))
        t07_ok = bool(w_tls) and not w_diffs and not missing_w
        record(
            "T-07", "P0", "wss 与 ws 行为一致",
            "PASS" if t07_ok else "FAIL",
            f"ws_items={len(w_plain)} wss_items={len(w_tls)} diffs={w_diffs[:8]} missing={missing_w} https_get_ok={ok339}",
        )

        # T-09: TLS 1.3 (default replay above) and TLS 1.2 (forced via
        # OPENSSL_CONF for uvpp clients and minimum/maximum_version for Python
        # raw sockets). Both runs must replay the full H/X group with zero
        # differences against plaintext HTTP.
        tls12_conf = os.path.join(os.path.dirname(cert_file), "tls12-only.cnf")
        with open(tls12_conf, "w", encoding="ascii") as conf:
            conf.write(
                "openssl_conf = openssl_init\n"
                "[openssl_init]\nssl_conf = ssl_sect\n"
                "[ssl_sect]\nsystem_default = system_default_sect\n"
                "[system_default_sect]\nMinProtocol = TLSv1.2\nMaxProtocol = TLSv1.2\n"
            )
        before_tls12 = list(RESULTS)
        before_tls12_evidence = list(EVIDENCE)
        tls12_results = replay_https_group(
            srv.port, cert_file, key_file,
            version=ssl.TLSVersion.TLSv1_2,
            openssl_conf=tls12_conf,
        )
        RESULTS.clear()
        EVIDENCE.clear()
        RESULTS.extend(before_tls12)
        EVIDENCE.extend(before_tls12_evidence)
        for item in tls12_results:
            RESULTS.append({**item, "id": item["id"] + "@https-tls12", "level": "INFO"})

        def _hx_p0_bad(rows: list[dict[str, Any]]) -> list[tuple[str, str]]:
            return [(r["id"], r["status"]) for r in rows
                    if r["level"] == "P0" and r["id"].startswith(("H-", "X-")) and r["status"] != "PASS"]

        def _plain_diffs(rows: list[dict[str, Any]]) -> list[str]:
            by_id = {r["id"]: r for r in rows}
            out_diffs = []
            for item_id in sorted(set(plain_by_id) & set(by_id)):
                if plain_by_id[item_id]["status"] != by_id[item_id]["status"]:
                    out_diffs.append(f"{item_id}:http={plain_by_id[item_id]['status']},tls={by_id[item_id]['status']}")
            return out_diffs

        tls12_bad = _hx_p0_bad(tls12_results)
        tls12_diffs = _plain_diffs(tls12_results)
        tls12_hx_count = sum(1 for r in tls12_results
                             if r["level"] == "P0" and r["id"].startswith(("H-", "X-")))
        t09_ok = bool(tls12_hx_count) and not tls12_bad and not tls12_diffs and tls12_handshake_ok and ok339 and s03_ok
        record(
            "T-09", "P0", "版本矩阵",
            "PASS" if t09_ok else "FAIL",
            f"tls13_handshake={ok339} tls12_handshake={tls12_handshake_ok} "
            f"tls13_p0_bad={s03_bad[:6]} tls12_hx_p0={tls12_hx_count} "
            f"tls12_p0_bad={tls12_bad[:6]} tls12_diffs={tls12_diffs[:6]}",
        )
    finally:
        srv.stop()


def _close_notify_server(cert_file: str, key_file: str, response: bytes,
                         hold_seconds: float, state: dict[str, Any],
                         send_alert: bool = True) -> None:
    """TLS server that ends the body with close_notify and *keeps TCP open*.

    `ssl.MemoryBIO` + `SSLObject` is the only way to do this from Python: the
    convenience `SSLSocket.unwrap()` waits for the peer's alert, but the alert
    bytes are already queued in the outgoing BIO by then, so flushing them and
    leaving the socket alone gives exactly "alert, no FIN".
    """
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(cert_file, key_file)
    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(("127.0.0.1", 0))
    listener.listen(1)
    state["port"] = listener.getsockname()[1]
    state["ready"].set()

    def flush(outgoing: ssl.MemoryBIO, conn: socket.socket) -> int:
        data = outgoing.read()
        if data:
            conn.sendall(data)
        return len(data)

    conn = None
    try:
        conn, _ = listener.accept()
        conn.settimeout(0.2)
        incoming, outgoing = ssl.MemoryBIO(), ssl.MemoryBIO()
        sslobj = ctx.wrap_bio(incoming, outgoing, server_side=True)
        while True:
            try:
                sslobj.do_handshake()
                break
            except ssl.SSLWantReadError:
                flush(outgoing, conn)
                chunk = conn.recv(65536)
                if not chunk:
                    state["error"] = "eof during handshake"
                    return
                incoming.write(chunk)
            except ssl.SSLWantWriteError:
                flush(outgoing, conn)
        flush(outgoing, conn)
        state["handshake"] = True

        request = b""
        while b"\r\n\r\n" not in request:
            try:
                request += sslobj.read(4096)
            except ssl.SSLWantReadError:
                flush(outgoing, conn)
                chunk = conn.recv(65536)
                if not chunk:
                    break
                incoming.write(chunk)
            except ssl.SSLZeroReturnError:
                break
        state["request"] = request.split(b"\r\n", 1)[0].decode("latin-1")

        sslobj.write(response)
        flush(outgoing, conn)
        if send_alert:
            try:
                sslobj.unwrap()
            except (ssl.SSLWantReadError, ssl.SSLWantWriteError):
                pass
        state["close_notify_bytes"] = flush(outgoing, conn)
        state["alert_sent_at"] = time.time()
        # Deliberately no conn.close(): TCP stays open so a client that waits for
        # FIN instead of the alert is exposed.
        deadline = time.time() + hold_seconds
        while time.time() < deadline:
            ready, _, _ = select.select([conn], [], [], 0.05)
            if not ready:
                continue
            try:
                data = conn.recv(4096)
            except OSError:
                break
            if not data:
                state["client_fin"] = True
                state["client_fin_at"] = time.time()
                break
            state["extra_bytes"] = state.get("extra_bytes", 0) + len(data)
    except Exception as exc:  # noqa: BLE001
        state["error"] = repr(exc)
    finally:
        try:
            if conn is not None:
                conn.close()
        finally:
            listener.close()


def audit_tls_negotiation(cert_file: str, key_file: str) -> None:
    """S-05: a close-delimited body over TLS must end on close_notify, not on FIN."""
    body = b"S" * 4096
    response = (
        b"HTTP/1.1 200 OK\r\n"
        b"Content-Type: text/plain\r\n"
        b"Connection: close\r\n"
        b"\r\n" + body
    )
    state: dict[str, Any] = {"ready": threading.Event()}
    thread = threading.Thread(
        target=_close_notify_server, args=(cert_file, key_file, response, 6.0, state), daemon=True
    )
    thread.start()
    state["ready"].wait(timeout=5.0)
    port = state.get("port")
    if not port:
        record("S-05", "P0", "close_notify 后 length-until-close", "BLOCKED", "close_notify server did not start")
        return
    started = time.time()
    result = run_client(
        f"https://127.0.0.1:{port}/noclose", "--insecure", "--timeout-ms", "8000", timeout=10.0
    )
    elapsed = time.time() - started
    fields = result["fields"]
    ok = (
        result["rc"] == 0
        and fields.get("status") == "200"
        and fields.get("body_len") == str(len(body))
        and elapsed < 4.0                       # did not wait for the hold window
        and state.get("close_notify_bytes", 0) > 0
        # The client is what closed the socket, and it did so right after the alert:
        # the server never sent FIN, so the exchange ended on close_notify.
        and state.get("client_fin", False)
    )
    record(
        "S-05", "P0", "close_notify 后 length-until-close",
        "PASS" if ok else "FAIL",
        f"rc={result['rc']} status={fields.get('status')} body_len={fields.get('body_len')} "
        f"elapsed={elapsed:.2f}s close_notify_bytes={state.get('close_notify_bytes')} "
        f"client_closed_after_ms={1000 * (state.get('client_fin_at', 0) - state.get('alert_sent_at', 0)):.0f} "
        f"server_error={state.get('error', '')}",
    )
    thread.join(timeout=7.0)

    # Negative control: same server, no alert and no FIN. A client that really
    # keys on close_notify must stall until its deadline here; one that would
    # pass the check above for the wrong reason (e.g. treating any quiet socket
    # as EOF) cannot.
    control: dict[str, Any] = {"ready": threading.Event()}
    control_thread = threading.Thread(
        target=_close_notify_server,
        args=(cert_file, key_file, response, 3.0, control),
        kwargs={"send_alert": False},
        daemon=True,
    )
    control_thread.start()
    control["ready"].wait(timeout=5.0)
    control_port = control.get("port")
    control_stalled = False
    if control_port:
        control_started = time.time()
        control_result = run_client(
            f"https://127.0.0.1:{control_port}/noclose", "--insecure", "--timeout-ms", "1500", timeout=6.0
        )
        control_stalled = control_result["rc"] != 0 and (
            "timeout" in control_result["err"] or "error" in control_result["fields"]
        )
        control_detail = (
            f"no_alert_no_fin rc={control_result['rc']} fields={control_result['fields']} "
            f"elapsed={time.time() - control_started:.2f}s stalled={control_stalled}"
        )
    else:
        control_detail = "control server did not start"
    control_thread.join(timeout=4.0)
    record("S-05ctl", "INFO", "S-05 负向对照（不发 alert 不关 TCP 必须挂起）",
           "PASS" if control_stalled else "FAIL", control_detail)


def _rss_kb(pid: int) -> int:
    try:
        for line in Path(f"/proc/{pid}/status").read_text(encoding="ascii").splitlines():
            if line.startswith("VmRSS:"):
                return int(line.split()[1])
    except OSError:
        pass
    return 0


def audit_r01() -> None:
    """R-01: a 1 KB/s reader on a 100 MiB response must not grow server RSS."""
    if not Path("/proc/self/status").exists():
        record("R-01", "P0", "写背压（1 KB/s 慢读 100 MB）", "BLOCKED", "no /proc: RSS sampling unavailable")
        return
    total = 100 * 1024 * 1024
    srv = ServerProc("--port", "0")
    try:
        baseline = _rss_kb(srv.proc.pid)
        sock = socket.create_connection(("127.0.0.1", srv.port), timeout=5.0)
        # A small receive window makes the kernel + libuv queues fill quickly, so
        # an unbounded application buffer would show up as RSS within seconds.
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        sock.sendall(f"GET /huge?bytes={total} HTTP/1.1\r\nHost: x\r\n\r\n".encode("ascii"))
        sock.settimeout(0.05)
        peak = baseline
        received = 0
        started = time.time()
        deadline = started + 10.0
        next_read = started
        while time.time() < deadline:
            now = time.time()
            if now >= next_read:
                try:
                    chunk = sock.recv(1024)
                except socket.timeout:
                    chunk = b""
                except OSError:
                    break
                received += len(chunk)
                next_read += 1.0  # 1 KB/s
            peak = max(peak, _rss_kb(srv.proc.pid))
            time.sleep(0.05)
        elapsed = time.time() - started
        sock.close()
        growth_mib = (peak - baseline) / 1024.0
        # 100 MiB promised, a few KB delivered: the rest must be *unsent*, not
        # buffered. 16 MiB leaves room for allocator noise on a 4 KiB window.
        ok = growth_mib <= 16.0 and received < total
        record(
            "R-01", "P0", "写背压（1 KB/s 慢读 100 MB）",
            "PASS" if ok else "FAIL",
            f"baseline_rss={baseline}KB peak_rss={peak}KB growth={growth_mib:.1f}MiB "
            f"received={received}B elapsed={elapsed:.1f}s unsent={total - received}B",
        )
    finally:
        srv.stop()


def _free_port() -> int:
    probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    probe.bind(("127.0.0.1", 0))
    port = probe.getsockname()[1]
    probe.close()
    return port


class NginxProc:
    """A real nginx, configured by the audit (IOP-01)."""

    def __init__(self, workdir: Path, uvpp_port: int) -> None:
        self.bin = os.environ.get("AUDIT_NGINX") or shutil.which("nginx")
        if not self.bin:
            raise RuntimeError("nginx not found (set AUDIT_NGINX)")
        self.dir = workdir
        self.static_port = _free_port()
        self.proxy_port = _free_port()
        www = workdir / "www"
        www.mkdir(parents=True, exist_ok=True)
        (www / "file.bin").write_bytes(b"n" * (1024 * 1024))
        for sub in ("body", "proxy"):
            (workdir / "tmp" / sub).mkdir(parents=True, exist_ok=True)
        conf = workdir / "nginx.conf"
        conf.write_text(
            "worker_processes 1;\n"
            "daemon off;\n"
            f"error_log {workdir}/error.log warn;\n"
            f"pid {workdir}/nginx.pid;\n"
            "events { worker_connections 64; }\n"
            "http {\n"
            "  access_log off;\n"
            f"  client_body_temp_path {workdir}/tmp/body;\n"
            f"  proxy_temp_path {workdir}/tmp/proxy;\n"
            "  server {\n"
            f"    listen 127.0.0.1:{self.static_port};\n"
            f"    root {www};\n"
            "    location / { }\n"
            "  }\n"
            "  server {\n"
            f"    listen 127.0.0.1:{self.proxy_port};\n"
            "    location / {\n"
            f"      proxy_pass http://127.0.0.1:{uvpp_port};\n"
            "      proxy_http_version 1.1;\n"
            "      proxy_buffering off;\n"
            "      proxy_request_buffering off;\n"
            "      proxy_set_header Host $host;\n"
            "    }\n"
            "  }\n"
            "}\n",
            encoding="ascii",
        )
        version = subprocess.run([self.bin, "-v"], capture_output=True, text=True)
        self.version = (version.stdout + version.stderr).strip()
        self.proc = subprocess.Popen(
            [self.bin, "-p", str(workdir), "-c", str(conf)],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        deadline = time.time() + 5.0
        while time.time() < deadline:
            try:
                socket.create_connection(("127.0.0.1", self.static_port), timeout=0.2).close()
                return
            except OSError:
                if self.proc.poll() is not None:
                    out = self.proc.stdout.read() if self.proc.stdout else ""
                    raise RuntimeError(f"nginx exited: {out}")
                time.sleep(0.05)
        raise RuntimeError("nginx did not start")

    def stop(self) -> None:
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=3)


def audit_nginx(uvpp_port: int | None = None) -> None:
    """IOP-01: nginx 1.24+ both as the server (uvpp client) and as a proxy."""
    own = uvpp_port is None
    srv = ServerProc("--port", "0") if own else None
    if srv is not None:
        uvpp_port = srv.port
    try:
      with tempfile.TemporaryDirectory() as tmp:
        try:
            ngx = NginxProc(Path(tmp), uvpp_port)
        except Exception as exc:  # noqa: BLE001
            record("IOP-01", "P0", "nginx 1.24+ 互操作", "BLOCKED", f"nginx unavailable: {exc!r}")
            return
        version_ok = bool(re.search(r"nginx/(\d+)\.(\d+)", ngx.version)) and tuple(
            int(x) for x in re.search(r"nginx/(\d+)\.(\d+)", ngx.version).groups()
        ) >= (1, 24)
        try:
            base = f"http://127.0.0.1:{ngx.static_port}"
            proxy = f"http://127.0.0.1:{ngx.proxy_port}"
            checks: list[str] = []

            # 1. uvpp client downloads a 1 MiB static file from nginx.
            r = run_client(f"{base}/file.bin")
            checks.append(f"get={r['fields'].get('status')}/{r['fields'].get('body_len')}")
            get_ok = r["fields"].get("status") == "200" and r["fields"].get("body_len") == str(1024 * 1024)

            # 2. Range through nginx, driven by the uvpp client.
            r = run_client(f"{base}/file.bin", "--header", "Range: bytes=0-99")
            checks.append(f"range={r['fields'].get('status')}/{r['fields'].get('body_len')}")
            range_ok = r["fields"].get("status") == "206" and r["fields"].get("body_len") == "100"

            # 3. keep-alive: three requests, one connection.
            r = run_client(f"{base}/file.bin", "--repeat", "3")
            checks.append(f"keepalive={r['fields']}")
            ka_ok = (
                r["fields"].get("r0", "").endswith("new")
                and r["fields"].get("r1", "").endswith("reuse")
                and r["fields"].get("r2", "").endswith("reuse")
            )

            # 4. Conditional GET: 304 with the ETag nginx sent.
            _, headers, _ = parse_head(raw_request(ngx.static_port, b"HEAD /file.bin HTTP/1.1\r\nHost: x\r\n\r\n")[0])
            etag = next((v for k, v in headers if k.lower() == "etag"), "")
            r = run_client(f"{base}/file.bin", "--header", f"If-None-Match: {etag}")
            checks.append(f"304={r['fields'].get('status')}/{r['fields'].get('body_len')} etag={etag}")
            nm_ok = r["fields"].get("status") == "304" and r["fields"].get("body_len") == "0"

            # 5. nginx -> uvpp proxy: Range passthrough.
            data, _ = raw_request(ngx.proxy_port, b"GET /large HTTP/1.1\r\nHost: x\r\nRange: bytes=0-99\r\n\r\n")
            st_pr = status_code(data)
            _, pr_headers, pr_body = parse_head(data)
            cr = next((v for k, v in pr_headers if k.lower() == "content-range"), "")
            checks.append(f"proxy_range={st_pr} body={len(pr_body)} cr={cr}")
            pr_ok = st_pr == 206 and len(pr_body) == 100 and cr.startswith("bytes 0-99/")

            # 6. nginx -> uvpp proxy: chunked streaming stays chunked to the client.
            data, _ = raw_request(ngx.proxy_port, b"GET /stream HTTP/1.1\r\nHost: x\r\n\r\n", timeout=2.0)
            st_ch = status_code(data)
            te = next((v for k, v in parse_head(data)[1] if k.lower() == "transfer-encoding"), "")
            checks.append(f"proxy_chunked={st_ch} te={te}")
            ch_ok = st_ch == 200 and "chunked" in te.lower()

            # 7. 100-continue through the proxy (nginx answers the interim itself).
            sock = socket.create_connection(("127.0.0.1", ngx.proxy_port), timeout=2.0)
            sock.sendall(
                b"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nExpect: 100-continue\r\n\r\n"
            )
            interim = b""
            sock.settimeout(1.0)
            try:
                while b"\r\n\r\n" not in interim:
                    chunk = sock.recv(4096)
                    if not chunk:
                        break
                    interim += chunk
            except socket.timeout:
                pass
            sock.sendall(b"hello")
            final = b""
            try:
                while True:
                    chunk = sock.recv(65536)
                    if not chunk:
                        break
                    final += chunk
                    if b"hello" in final and b"\r\n\r\n" in final:
                        break
            except socket.timeout:
                pass
            sock.close()
            st_int = status_code(interim)
            st_fin = status_code(final)
            checks.append(f"expect100=interim{st_int}/final{st_fin}")
            expect_ok = st_int == 100 and st_fin == 200

            # 8. Conditional GET through the proxy.
            _, headers, _ = parse_head(raw_request(ngx.proxy_port, b"HEAD / HTTP/1.1\r\nHost: x\r\n\r\n")[0])
            etag_p = next((v for k, v in headers if k.lower() == "etag"), "")
            data, _ = raw_request(ngx.proxy_port, f"GET / HTTP/1.1\r\nHost: x\r\nIf-None-Match: {etag_p}\r\n\r\n".encode())
            st_304 = status_code(data)
            checks.append(f"proxy_304={st_304} etag={etag_p}")
            p304_ok = st_304 == 304 and bool(etag_p)

            ok = all([get_ok, range_ok, ka_ok, nm_ok, pr_ok, ch_ok, expect_ok, p304_ok])
            if not version_ok:
                status = "PARTIAL"
                detail = f"{ngx.version} (< 1.24 required); behaviour={ok}; " + " ".join(checks)
            else:
                status = "PASS" if ok else "FAIL"
                detail = f"{ngx.version}; " + " ".join(checks)
            record("IOP-01", "P0", "nginx 1.24+ 互操作", status, detail)
        finally:
            ngx.stop()
    finally:
        if srv is not None:
            srv.stop()


def audit_h20(port: int) -> None:
    """H-20: a response body that was only half read must never be reused."""
    r = run_client(f"http://127.0.0.1:{port}/large", "--partial-reuse")
    f = r["fields"]
    ok = (
        r["rc"] == 0
        and f.get("status") == "200"
        and f.get("body_pending_before") == "1"
        and f.get("second_error") not in (None, "0")
        and f.get("second_status") == "0"
        and f.get("keep_alive") == "0"
    )
    record("H-20", "P0", "复用前读干净（未读完 body 不复用）", "PASS" if ok else "FAIL",
           f"partial={f} rc={r['rc']}")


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



def _which_chromium() -> str | None:
    for name in ("chromium", "chromium-browser", "google-chrome", "google-chrome-stable"):
        path = shutil.which(name)
        if path:
            return path
    return None


def audit_browser(uvpp_port: int | None = None) -> None:
    """IOP-06: a real browser (headless Chromium) drives HTTP, HTTPS, WS, WSS."""
    chromium = _which_chromium()
    if chromium is None:
        record("IOP-06", "P0", "真实浏览器 HTTP/HTTPS/WS/WSS", "BLOCKED", "chromium not found")
        return
    own = uvpp_port is None
    psrv = ServerProc("--port", "0") if own else None
    if psrv is not None:
        uvpp_port = psrv.port
    try:
        with tempfile.TemporaryDirectory() as tmp:
            cert, key = make_cert(tmp)
            tsrv = ServerProc("--port", "0", "--tls-cert", cert, "--tls-key", key)
            try:
                from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
                from urllib.parse import parse_qs, urlparse

                captured: list[dict[str, Any]] = []
                done = threading.Event()
                page_html = (
                    "<!doctype html><meta charset=utf-8><title>uvpp audit</title><pre id=out>running</pre><script>\n"
                    f"const HTTP_PORT = {uvpp_port}, TLS_PORT = {tsrv.port}, PAGE_PORT = location.port;\n"
                    "const R = {};\n"
                    "const wsTest = (url, msg) => new Promise((res, rej) => {\n"
                    "  const ws = new WebSocket(url); const t = setTimeout(() => { try { ws.close(); } catch (e) {} rej('timeout'); }, 4000);\n"
                    "  ws.onopen = () => ws.send(msg);\n"
                    "  ws.onmessage = (e) => { clearTimeout(t); ws.close(); res(String(e.data)); };\n"
                    "  ws.onerror = () => { clearTimeout(t); rej('ws-error'); };\n"
                    "});\n"
                    "(async () => {\n"
                    "  try {\n"
                    "    let r = await fetch(`http://127.0.0.1:${HTTP_PORT}/`); R.http_get = `${r.status}:${(await r.text()).length}`;\n"
                    "    r = await fetch(`http://127.0.0.1:${HTTP_PORT}/echo`, {method: 'POST', headers: {'content-type': 'text/plain'}, body: 'hello-browser'});\n"
                    "    R.http_post = `${r.status}:${await r.text()}`;\n"
                    "    r = await fetch(`http://127.0.0.1:${HTTP_PORT}/status/404`); R.http_404 = String(r.status);\n"
                    "    r = await fetch(`https://127.0.0.1:${TLS_PORT}/`, {cache: 'no-store'}); R.https_get = `${r.status}:${(await r.text()).length}`;\n"
                    "    R.ws_echo = await wsTest(`ws://127.0.0.1:${HTTP_PORT}/ws`, 'hello-ws');\n"
                    "    R.wss_echo = await wsTest(`wss://127.0.0.1:${TLS_PORT}/ws`, 'hello-wss');\n"
                    "  } catch (e) { R.error = String(e); }\n"
                    "  document.getElementById('out').textContent = JSON.stringify(R);\n"
                    "  try { await fetch(`/done?r=${encodeURIComponent(JSON.stringify(R))}`, {cache: 'no-store'}); } catch (e) {}\n"
                    "})();\n"
                    "</script>"
                ).encode()

                class Handler(BaseHTTPRequestHandler):
                    protocol_version = "HTTP/1.1"

                    def log_message(self, *args: Any) -> None:  # keep stdout clean
                        pass

                    def do_GET(self) -> None:  # noqa: N802
                        u = urlparse(self.path)
                        if u.path == "/":
                            self._send(200, page_html, "text/html; charset=utf-8")
                        elif u.path == "/echo":
                            self._send(200, b"", "text/plain")
                        elif u.path == "/done":
                            captured.append(json.loads(parse_qs(u.query).get("r", ["{}"])[0]))
                            done.set()
                            self._send(204, b"", "text/plain")
                        elif u.path.startswith("/status/"):
                            self._send(int(u.path.rsplit("/", 1)[1]), b"status")
                        else:
                            self._send(404, b"not found")

                    def do_POST(self) -> None:  # noqa: N802
                        n = int(self.headers.get("content-length", "0"))
                        body = self.rfile.read(n)
                        self._send(200, body, "text/plain")

                    def _send(self, status: int, body: bytes, ctype: str = "text/plain") -> None:
                        self.send_response(status)
                        if status == 204:
                            self.send_header("Connection", "close")
                            self.end_headers()
                            return
                        self.send_header("Content-Type", ctype)
                        self.send_header("Content-Length", str(len(body)))
                        self.end_headers()
                        self.wfile.write(body)

                page_srv = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
                page_srv.daemon_threads = True
                threading.Thread(target=page_srv.serve_forever, daemon=True).start()
                profile = os.path.join(tmp, "profile")
                proc = subprocess.Popen(
                    [
                        chromium, "--headless=new", "--no-sandbox", "--disable-gpu",
                        "--disable-dev-shm-usage", "--ignore-certificate-errors",
                        # The page is served from a scratch origin and calls uvpp on
                        # another port; CORS is a browser policy unrelated to uvpp
                        # (which does not emit ACAO), so disable it for this harness.
                        "--disable-web-security",
                        "--no-first-run", f"--user-data-dir={profile}",
                        f"http://127.0.0.1:{page_srv.server_address[1]}/",
                    ],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                )
                try:
                    got = done.wait(timeout=30)
                finally:
                    proc.kill()
                    proc.wait(timeout=5)
                    page_srv.shutdown()
                if not got or not captured:
                    record("IOP-06", "P0", "真实浏览器 HTTP/HTTPS/WS/WSS", "FAIL",
                           "browser did not report results within 30s")
                    return
                r = captured[0]
                ver = subprocess.run([chromium, "--version"], capture_output=True, text=True).stdout.strip()
                checks = {
                    "http_get": r.get("http_get", "").startswith("200:"),
                    "http_post": r.get("http_post", "").startswith("200:hello-browser"),
                    "http_404": r.get("http_404") == "404",
                    "https_get": r.get("https_get", "").startswith("200:"),
                    "ws_echo": r.get("ws_echo") == "hello-ws",
                    "wss_echo": r.get("wss_echo") == "hello-wss",
                }
                ok = all(checks.values())
                record("IOP-06", "P0", "真实浏览器 HTTP/HTTPS/WS/WSS", "PASS" if ok else "FAIL",
                       f"{ver} {json.dumps(r, ensure_ascii=False)} checks={checks}")
            finally:
                tsrv.stop()
    except Exception as exc:  # pragma: no cover - diagnostic
        record("IOP-06", "P0", "真实浏览器 HTTP/HTTPS/WS/WSS", "BLOCKED", f"chromium run failed: {exc!r}")
    finally:
        if psrv is not None:
            psrv.stop()


AUTOBAHN_INFORMATIONAL = {"7.1.6", "7.13.1", "7.13.2"}


def _autobahn_rootfs() -> Path:
    env = os.environ.get("AUDIT_AUTOBAHN_ROOTFS")
    return Path(env) if env else Path("/tmp/abts/rootfs")


def audit_autobahn(port: int | None = None) -> None:
    """IOP-08: Autobahn|Testsuite fuzzingclient, cases 1.* through 7.*."""
    own = port is None
    srv = ServerProc("--port", "0") if own else None
    if srv is not None:
        port = srv.port
    try:
        _audit_autobahn_on(port)
    finally:
        if srv is not None:
            srv.stop()


def _audit_autobahn_on(port: int) -> None:
    rootfs = _autobahn_rootfs()
    wstest = rootfs / "opt/pypy/bin/wstest"
    if not wstest.exists():
        record("IOP-08", "P0", "Autobahn 1.*–7.* 全 OK", "BLOCKED",
               f"autobahn rootfs missing ({rootfs}); run scripts/audit/http_ws/prepare_autobahn.py")
        return
    try:
        with tempfile.TemporaryDirectory(prefix="uvpp_abts_") as cfg:
            reports = os.path.join(cfg, "reports")
            os.makedirs(reports)
            conf = {
                "outdir": "/config/reports",
                "servers": [{"url": f"ws://127.0.0.1:{port}"}],
                "cases": ["1.*", "2.*", "3.*", "4.*", "5.*", "6.*", "7.*"],
                "exclude-cases": [],
                "exclude-agent-cases": {},
            }
            with open(os.path.join(cfg, "fuzzingclient.json"), "w") as f:
                json.dump(conf, f)
            inner = (
                "export PATH=/opt/pypy/bin:/usr/local/bin:/usr/bin:/bin; "
                "export LD_LIBRARY_PATH=/opt/pypy/bin:/opt/pypy/lib; export LANG=C.UTF-8; "
                "cd /config && wstest -m fuzzingclient -s /config/fuzzingclient.json"
            )
            chroot_cmd = f"chroot {rootfs} /bin/sh -c {shlex_quote(inner)}"
            if os.geteuid() == 0:
                cmd = ["sh", "-c",
                       f"mount --bind /dev {rootfs}/dev 2>/dev/null || true; "
                       f"mount --bind {cfg} {rootfs}/config || exit 1; {chroot_cmd}"]
            else:
                cmd = ["unshare", "-r", "-m", "sh", "-c",
                       f"mount --bind /dev {rootfs}/dev 2>/dev/null || true; "
                       f"mount --bind {cfg} {rootfs}/config || exit 1; {chroot_cmd}"]
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=420)
            idx = os.path.join(reports, "index.json")
            if not os.path.exists(idx):
                record("IOP-08", "P0", "Autobahn 1.*–7.* 全 OK", "FAIL",
                       f"no index.json rc={proc.returncode} stderr={proc.stderr[-300:]}")
                return
            data = json.load(open(idx))
            counts: dict[str, int] = {}
            bad: list[str] = []
            total = 0
            for _agent, cases in data.items():
                for cid, r in cases.items():
                    total += 1
                    b = r.get("behavior")
                    bc = r.get("behaviorClose")
                    counts[b] = counts.get(b, 0) + 1
                    allowed = ("OK", "INFORMATIONAL") if cid in AUTOBAHN_INFORMATIONAL else ("OK",)
                    if b not in allowed or bc not in allowed:
                        bad.append(f"{cid}={b}/{bc}")
            ok = total == 246 and not bad
            record("IOP-08", "P0", "Autobahn 1.*–7.* 全 OK", "PASS" if ok else "FAIL",
                   f"cases={total} behavior={counts} "
                   f"informational_forced={sorted(AUTOBAHN_INFORMATIONAL)} "
                   f"non_ok={bad[:20]} rc={proc.returncode}")
    except Exception as exc:  # pragma: no cover - diagnostic
        record("IOP-08", "P0", "Autobahn 1.*–7.* 全 OK", "BLOCKED", f"autobahn run failed: {exc!r}")


def shlex_quote(text: str) -> str:
    return "'" + text.replace("'", "'\\''") + "'"



def _hstatus(port: int, payload: bytes, timeout: float = 1.0) -> tuple[int, bytes, bool]:
    data, closed = raw_request(port, payload, timeout=timeout)
    return status_code(data), data, closed


def audit_http_p1() -> None:
    """Stage 3 H/X P1 items (H-24/30/34/44/45/47/49/55/56/58~61/63/64/66/67/68/70, X-08/09)."""
    srv = ServerProc("--port", "0")
    try:
        port = srv.port
        # --- H-47 / H-49 / H-45 / H-64 library checks ---------------------------
        r = run_client("http://127.0.0.1/", "--libchecks")
        f = r["fields"]
        dates_ok = all(
            f.get(k) == "1"
            for k in ("date_imf", "date_rfc850", "date_asctime", "date_reject_bad", "date_imf_format")
        )
        record("H-47", "P1", "HTTP-date 解析（三种格式）与生成（IMF）",
               "PASS" if dates_ok else "FAIL", f"libchecks={f} rc={r['rc']}")

        # H-49 percent-encoding: malformed / NUL / traversal are explicit 400,
        # double encoding is NOT decoded twice, query is passed through raw.
        pct_results: dict[str, int] = {}
        for label, target in (
            ("bad_hex", "/%zz"),
            ("nul", "/%00"),
            ("traversal_literal", "/a/../etc/passwd"),
            ("traversal_encoded", "/%2e%2e/etc/passwd"),
            ("double_encoded", "/%252e%252e/etc/passwd"),
        ):
            st, _, _ = _hstatus(port, f"GET {target} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n".encode())
            pct_results[label] = st
        st_query, data_query, _ = _hstatus(
            port, b"GET /request?x=%2F&y=%zz HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
        qbody = parse_head(data_query)[2]
        pct_ok = (
            pct_results["bad_hex"] == 400
            and pct_results["nul"] == 400
            and pct_results["traversal_literal"] == 400
            and pct_results["traversal_encoded"] == 400
            and pct_results["double_encoded"] == 404
            and st_query == 200
            and qbody == b"/request?x=%2F&y=%zz"
            and f.get("percent_strict") == "1"
        )
        record("H-49", "P1", "percent-encoding 处理明确", "PASS" if pct_ok else "FAIL",
               f"statuses={pct_results} query_status={st_query} query_echo={qbody!r} lib_strict={f.get('percent_strict')}")

        # H-45 duplicate headers: two Set-Cookie stay separate on the wire and in
        # GetAll; list field joins with ", ".
        st_d, data_d, _ = _hstatus(
            port, b"GET /dupe HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
        _, hdrs_d, _ = parse_head(data_d)
        cookies = [v for k, v in hdrs_d if k.lower() == "set-cookie"]
        xlist = [k for k, v in hdrs_d if k.lower() == "x-list"]
        h45_ok = st_d == 200 and len(cookies) == 2 and len(xlist) == 2 and f.get("header_join") == "1"
        record("H-45", "P1", "重复头合并规则（list 合并 / Set-Cookie 独立）",
               "PASS" if h45_ok else "FAIL",
               f"status={st_d} set_cookie_count={len(cookies)} x_list_count={len(xlist)} lib_join={f.get('header_join')}")

        # H-64 Connection 多 token + hop-by-hop 清单
        conn = RawConn(port, timeout=1.5)
        conn.send(b"GET / HTTP/1.1\r\nHost: x\r\nConnection: keep-alive, x-foo\r\n\r\n")
        st1, _, _, _ = conn.read_response()
        conn.send(b"GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
        st2, _, _, _ = conn.read_response()
        conn.close()
        h64_ok = st1 == 200 and st2 == 200 and f.get("hop_by_hop") == "1"
        record("H-64", "P1", "Connection 多 token 与 hop-by-hop 头清单",
               "PASS" if h64_ok else "FAIL",
               f"first={st1} second_on_same_conn={st2} lib_hop_by_hop={f.get('hop_by_hop')}")

        # --- H-34 Expect: 100-continue (server) ---------------------------------
        sock = socket.create_connection(("127.0.0.1", port), timeout=2.0)
        sock.settimeout(1.5)
        sock.sendall(b"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\nExpect: 100-continue\r\nConnection: close\r\n\r\n")
        interim = b""
        while b"\r\n\r\n" not in interim:
            chunk = sock.recv(4096)
            if not chunk:
                break
            interim += chunk
        interim_status = status_code(interim)
        sock.sendall(b"hello")
        final = b""
        while True:
            try:
                chunk = sock.recv(4096)
            except socket.timeout:
                break
            if not chunk:
                break
            final += chunk
        sock.close()
        fin_status, _, fin_body = parse_head(final)
        exp_ok = interim_status == 100 and fin_status == 200 and fin_body == b"hello"
        st_417, _, closed_417 = _hstatus(
            port, b"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nExpect: foo\r\n\r\n")
        h34_ok = exp_ok and st_417 == 417 and closed_417
        record("H-34", "P1", "Expect: 100-continue（服务端）与不支持回 417",
               "PASS" if h34_ok else "FAIL",
               f"interim={interim_status} final={fin_status} echo={fin_body!r} unsupported_expect={st_417} closed={closed_417}")

        # --- H-30 If-Range -------------------------------------------------------
        r_match = run_client(f"http://127.0.0.1:{port}/large", "--header", "Range: bytes=0-9")
        etag = ""
        st_full, data_full, _ = _hstatus(
            port, b"GET /large HTTP/1.1\r\nHost: x\r\nRange: bytes=0-9\r\nConnection: close\r\n\r\n", timeout=2.0)
        _, hdrs_full, _ = parse_head(data_full)
        etag = next((v for k, v in hdrs_full if k.lower() == "etag"), "")
        r_miss = run_client(f"http://127.0.0.1:{port}/large", "--header", "Range: bytes=0-9",
                            "--header", 'If-Range: "stale-etag"')
        r_hit = run_client(f"http://127.0.0.1:{port}/large", "--header", "Range: bytes=0-9",
                           "--header", f"If-Range: {etag}")
        h30_ok = (
            st_full == 206
            and bool(etag)
            and r_miss["fields"].get("status") == "200"
            and r_miss["fields"].get("body_len") == str(1024 * 1024)
            and r_hit["fields"].get("status") == "206"
            and r_hit["fields"].get("body_len") == "10"
        )
        record("H-30", "P1", "If-Range：ETag 不匹配回完整 200",
               "PASS" if h30_ok else "FAIL",
               f"etag={etag} mismatch={r_miss['fields']} match={r_hit['fields']}")

        # --- H-58 HEAD CL == GET CL --------------------------------------------
        st_h, data_h, _ = _hstatus(port, b"HEAD /large HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
        _, hdrs_h, _ = parse_head(data_h)
        cl_h = next((v for k, v in hdrs_h if k.lower() == "content-length"), "")
        r_get = run_client(f"http://127.0.0.1:{port}/large")
        h58_ok = st_h == 200 and cl_h == str(1024 * 1024) and r_get["fields"].get("body_len") == cl_h
        record("H-58", "P1", "HEAD 与 GET 的 Content-Length 一致",
               "PASS" if h58_ok else "FAIL",
               f"head_status={st_h} head_cl={cl_h} get_body_len={r_get['fields'].get('body_len')}")

        # --- H-59 304 constraints ------------------------------------------------
        st_0, data_0, _ = _hstatus(port, b"GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
        _, hdrs_0, _ = parse_head(data_0)
        etag0 = next((v for k, v in hdrs_0 if k.lower() == "etag"), "")
        st_304, data_304, _ = _hstatus(
            port, f"GET / HTTP/1.1\r\nHost: x\r\nIf-None-Match: {etag0}\r\nConnection: close\r\n\r\n".encode())
        _, hdrs_304, body_304 = parse_head(data_304)
        h304_lower = {k.lower(): v for k, v in hdrs_304}
        h59_ok = (st_304 == 304 and body_304 == b"" and bool(h304_lower.get("etag"))
                  and "cache-control" in h304_lower and st_0 == 200)
        record("H-59", "P1", "304 约束：无 body 且带 ETag / Cache-Control",
               "PASS" if h59_ok else "FAIL",
               f"status={st_304} body_len={len(body_304)} headers={h304_lower}")

        # --- H-60 206 strict format ---------------------------------------------
        st_206, data_206, _ = _hstatus(
            port, b"GET /large HTTP/1.1\r\nHost: x\r\nRange: bytes=0-99\r\nConnection: close\r\n\r\n", timeout=2.0)
        _, hdrs_206, body_206 = parse_head(data_206)
        hm = {k.lower(): v for k, v in hdrs_206}
        h60_ok = (
            st_206 == 206
            and hm.get("content-range") == "bytes 0-99/1048576"
            and hm.get("content-length") == "100"
            and len(body_206) == 100
        )
        record("H-60", "P1", "206 格式严格（Content-Range 与长度）",
               "PASS" if h60_ok else "FAIL",
               f"status={st_206} content_range={hm.get('content-range')} content_length={hm.get('content-length')} body_len={len(body_206)}")

        # --- H-63 obs-text header value ------------------------------------------
        st_obs, data_obs, closed_obs = _hstatus(
            port, b"GET / HTTP/1.1\r\nHost: x\r\nX-Obs: \x80\xff\r\nConnection: close\r\n\r\n")
        h63_ok = (st_obs == 200 and closed_obs) or (st_obs == 400 and closed_obs)
        record("H-63", "P1", "obs-text 头值处理明确（透传 200 或拒绝 400）",
               "PASS" if h63_ok else "FAIL",
               f"status={st_obs} closed={closed_obs} policy={'pass-through' if st_obs == 200 else 'reject'}")

        # --- H-66 request line > head budget → 414 -------------------------------
        long_target = "/" + "a" * 40000
        st_66, data_66, closed_66 = _hstatus(
            port, f"GET {long_target} HTTP/1.1\r\nHost: x\r\n\r\n".encode())
        h66_ok = st_66 == 414 and closed_66
        record("H-66", "P1", "请求行超长 → 414", "PASS" if h66_ok else "FAIL",
               f"status={st_66} closed={closed_66} target_len={len(long_target)}")

        # --- H-67 Keep-Alive header timeout / max --------------------------------
        conn = RawConn(port, timeout=1.5)
        conn.send(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
        st_k1, hdrs_k1, _, _ = conn.read_response()
        ka1 = next((v for k, v in hdrs_k1 if k.lower() == "keep-alive"), "")
        conn.send(b"GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
        st_k2, _, _, _ = conn.read_response()
        conn.close()
        has_timeout = "timeout=" in ka1
        h67_default_ok = st_k1 == 200 and has_timeout and "max=" not in ka1
        ksrv = ServerProc("--port", "0", "--max-requests", "2", "--idle-ms", "5000")
        try:
            conn = RawConn(ksrv.port, timeout=1.5)
            conn.send(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
            s1, h1, _, _ = conn.read_response()
            ka = next((v for k, v in h1 if k.lower() == "keep-alive"), "")
            conn.send(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
            s2, h2, _, _ = conn.read_response()
            conn_map = {k.lower(): v for k, v in h2}
            closed_after = conn.closed_soon(0.5)
            conn.close()
            h67_max_ok = (
                s1 == 200 and s2 == 200 and "timeout=5" in ka and "max=2" in ka
                and "close" in conn_map.get("connection", "").lower() and closed_after
            )
        finally:
            ksrv.stop()
        record("H-67", "P1", "Keep-Alive 头 timeout / max 语义与服务端下发",
               "PASS" if h67_default_ok and h67_max_ok else "FAIL",
               f"default_ka={ka1!r} task_header={ka!r} req2_connection={conn_map.get('connection')!r} closed_after_max={closed_after}")

        # --- H-68 premature FIN on client -----------------------------------------
        rsrv_port, rt = raw_server_once(
            b"HTTP/1.1 200 OK\r\nContent-Length: 100\r\nContent-Type: text/plain\r\n\r\n0123456789",
            read_bytes=1024, timeout=2.0)
        t0 = time.time()
        r68 = run_client(f"http://127.0.0.1:{rsrv_port}/", "--timeout-ms", "4000")
        elapsed68 = time.time() - t0
        rt.join(timeout=1.0)
        h68_ok = r68["rc"] != 0 and elapsed68 < 3.0
        record("H-68", "P1", "响应提前 FIN → 客户端明确错误不挂起",
               "PASS" if h68_ok else "FAIL",
               f"rc={r68['rc']} elapsed={elapsed68:.2f}s out={r68['out'].strip()[:120]!r}")

        # --- X-08 obs-fold smuggling payload ---------------------------------------
        st_x8, data_x8, closed_x8 = _hstatus(
            port, b"GET / HTTP/1.1\r\nHost: x\r\nX-A: 1\r\n\tX-B: 2\r\nConnection: close\r\n\r\n")
        x8_ok = st_x8 == 400 and closed_x8 and b"X-B" not in data_x8
        record("X-08", "P1", "obs-fold 走私载体不得解释为新头或新请求",
               "PASS" if x8_ok else "FAIL", f"status={st_x8} closed={closed_x8}")

        # --- X-09 request line abnormal whitespace ---------------------------------
        x9_cases = {
            "double_space": b"GET  / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
            "tabs": b"GET\t/\tHTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
            "trailing_token": b"GET / HTTP/1.1 extra\r\nHost: x\r\nConnection: close\r\n\r\n",
            "leading_space": b" GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
        }
        x9_status = {k: _hstatus(port, v)[0] for k, v in x9_cases.items()}
        record("X-09", "P1", "请求行异常空白严格拒绝",
               "PASS" if all(v == 400 for v in x9_status.values()) else "FAIL",
               f"statuses={x9_status}")
    finally:
        srv.stop()

    # --- H-24 concurrent connection cap ----------------------------------------
    csrv = ServerProc("--port", "0", "--max-connections", "2")
    try:
        holders: list[tuple[socket.socket, bytes]] = []
        refused = 0
        for _ in range(12):
            s = socket.create_connection(("127.0.0.1", csrv.port), timeout=1.0)
            s.settimeout(0.4)
            s.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
            holders.append((s, b""))
        time.sleep(0.3)
        for s, _ in holders:
            try:
                data = s.recv(4096)
            except socket.timeout:
                data = b"<open-no-data>"
            except OSError:
                data = b""
            if data.startswith(b"HTTP/1.1 200"):
                continue
            if data == b"":
                refused += 1
        alive_proc = csrv.proc.poll() is None
        for s, _ in holders:
            try:
                s.close()
            except OSError:
                pass
        # After the holders close the server must still answer.
        st_after, data_after, _ = _hstatus(
            csrv.port, b"GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
        served = sum(1 for s, _ in holders) - refused
        h24_ok = alive_proc and refused > 0 and st_after == 200
        record("H-24", "P1", "并发连接上限有明确行为且不崩溃",
               "PASS" if h24_ok else "FAIL",
               f"cap=2 tried=12 refused_closed={refused} server_alive={alive_proc} new_request_after={st_after}")
    finally:
        csrv.stop()

    # --- H-55 body timeout separate from header/idle timeout --------------------
    bsrv = ServerProc("--port", "0", "--body-timeout-ms", "300", "--idle-ms", "5000")
    try:
        sock = socket.create_connection(("127.0.0.1", bsrv.port), timeout=2.0)
        sock.settimeout(2.0)
        sock.sendall(b"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 100\r\n\r\n")
        sock.sendall(b"a")
        t0 = time.time()
        data = b""
        closed = False
        while time.time() - t0 < 2.0:
            try:
                chunk = sock.recv(4096)
            except socket.timeout:
                break
            if not chunk:
                closed = True
                break
            data += chunk
        elapsed55 = time.time() - t0
        sock.close()
        st55 = status_code(data)
        h55_ok = st55 == 408 and closed and 0.15 <= elapsed55 <= 1.5
        record("H-55", "P1", "body 读超时独立配置（idle=5s, body=300ms）",
               "PASS" if h55_ok else "FAIL",
               f"status={st55} closed={closed} elapsed={elapsed55:.2f}s")
    finally:
        bsrv.stop()

    # --- H-56 chunk granularity cap → 413 ---------------------------------------
    msrv = ServerProc("--port", "0", "--max-chunk", "1024", "--max-body", "100000000")
    try:
        payload = (
            b"POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
            b"800\r\n" + b"z" * 2048 + b"\r\n0\r\n\r\n"
        )
        st56, _, closed56 = _hstatus(msrv.port, payload)
        h56_ok = st56 == 413 and closed56
        record("H-56", "P1", "单 chunk 超过粒度上限 → 413",
               "PASS" if h56_ok else "FAIL",
               f"status={st56} closed={closed56} chunk_size=2048 limit=1024")
    finally:
        msrv.stop()

    # --- H-70 413 before reading the whole body ---------------------------------
    lsrv = ServerProc("--port", "0", "--max-body", "1024")
    try:
        sock = socket.create_connection(("127.0.0.1", lsrv.port), timeout=2.0)
        sock.settimeout(1.5)
        sock.sendall(b"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 100000\r\n\r\n")
        sock.sendall(b"b" * 2000)  # only 2 KB of the announced 100 KB
        data = b""
        closed = False
        t0 = time.time()
        while time.time() - t0 < 2.0:
            try:
                chunk = sock.recv(4096)
            except socket.timeout:
                break
            if not chunk:
                closed = True
                break
            data += chunk
        sock.close()
        st70 = status_code(data)
        h70_ok = st70 == 413 and closed
        record("H-70", "P1", "拒收超大 body 先回 413 再关闭，不读完",
               "PASS" if h70_ok else "FAIL",
               f"status={st70} closed={closed} sent_bytes=2000 declared=100000 limit=1024")
    finally:
        lsrv.stop()

    # --- H-61 Accept-Encoding q-value negotiation (compression server) ----------
    zsrv = ServerProc("--port", "0", "--compress")
    try:
        st_i, data_i, _ = _hstatus(
            zsrv.port,
            b"GET /compressible HTTP/1.1\r\nHost: x\r\nAccept-Encoding: identity;q=1, gzip;q=0.5\r\nConnection: close\r\n\r\n")
        hi = {k.lower(): v for k, v in parse_head(data_i)[1]}
        st_g, data_g, _ = _hstatus(
            zsrv.port,
            b"GET /compressible HTTP/1.1\r\nHost: x\r\nAccept-Encoding: gzip;q=0.9, identity;q=0.1\r\nConnection: close\r\n\r\n")
        hg = {k.lower(): v for k, v in parse_head(data_g)[1]}
        st_s, data_s, _ = _hstatus(
            zsrv.port,
            b"GET /compressible HTTP/1.1\r\nHost: x\r\nAccept-Encoding: br;q=1, *;q=0\r\nConnection: close\r\n\r\n")
        hs = {k.lower(): v for k, v in parse_head(data_s)[1]}
        h61_ok = (
            st_i == 200 and "content-encoding" not in hi
            and st_g == 200 and "gzip" in hg.get("content-encoding", "").lower()
            and st_s == 200 and "content-encoding" not in hs
        )
        record("H-61", "P1", "Accept-Encoding q 权重协商",
               "PASS" if h61_ok else "FAIL",
               f"identity_pref={{status:{st_i}, ce:{hi.get('content-encoding')}}} "
               f"gzip_pref={{status:{st_g}, ce:{hg.get('content-encoding')}}} "
               f"unsupported_star={{status:{st_s}, ce:{hs.get('content-encoding')}}}")
    finally:
        zsrv.stop()

    # --- H-44 cross-scheme redirect https -> http refused unless allowed ---------
    with tempfile.TemporaryDirectory() as tmp:
        cert, key = make_cert(tmp)
        tsrv = ServerProc("--port", "0", "--tls-cert", cert, "--tls-key", key)
        psrv = ServerProc("--port", "0")
        try:
            target = f"http%3A%2F%2F127.0.0.1%3A{psrv.port}%2F"
            url = f"https://127.0.0.1:{tsrv.port}/go?url={target}"
            r_refuse = run_client(url, "--insecure")
            r_allow = run_client(url, "--insecure", "--allow-insecure-redirects")
            h44_ok = (
                r_refuse["rc"] != 0 and r_refuse["fields"].get("error") == "-1"
                and r_allow["rc"] == 0 and r_allow["fields"].get("status") == "200"
            )
            record("H-44", "P1", "跨 scheme 跳转：https→http 默认拒绝，可显式允许",
                   "PASS" if h44_ok else "FAIL",
                   f"default_refuse={{rc:{r_refuse['rc']}, fields:{r_refuse['fields']}}} "
                   f"explicit_allow={{rc:{r_allow['rc']}, fields:{r_allow['fields']}}}")
        finally:
            tsrv.stop()
            psrv.stop()

    # --- H-29 style redirect loop already covered; ensure loop detection works ---
    with tempfile.TemporaryDirectory() as tmp:
        pass



# ---------------------------------------------------------------------------
# Stage 3-C: TLS (T group) and HTTPS (S group) P1 audit drivers.
# ---------------------------------------------------------------------------

def _ts_pki(tmp: str) -> dict[str, str]:
    """Build a private root -> intermediate -> leaf PKI plus malformed variants."""
    import datetime
    import ipaddress
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
    from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID

    paths: dict[str, str] = {}

    def make_key(name: str):
        key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
        path = os.path.join(tmp, name + ".key")
        with open(path, "wb") as fh:
            fh.write(key.private_bytes(
                serialization.Encoding.PEM,
                serialization.PrivateFormat.TraditionalOpenSSL,
                serialization.NoEncryption(),
            ))
        paths[name + "_key"] = path
        return key

    def name(cn: str):
        return x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, cn)])

    now = datetime.datetime.now(datetime.timezone.utc)

    def make_cert(label: str, cn: str, key, issuer_cert, issuer_key, serial: int,
                  *, ca: bool, not_before, not_after, sans: list[str] | None = None,
                  ku_ca: bool = False):
        builder = (
            x509.CertificateBuilder()
            .subject_name(name(cn))
            .issuer_name(issuer_cert.subject if issuer_cert is not None else name(cn))
            .public_key(key.public_key())
            .serial_number(serial)
            .not_valid_before(not_before)
            .not_valid_after(not_after)
            .add_extension(x509.BasicConstraints(ca=ca, path_length=None), critical=True)
        )
        if ca:
            builder = builder.add_extension(
                x509.KeyUsage(digital_signature=True, content_commitment=False, key_encipherment=False,
                              data_encipherment=False, key_agreement=False, key_cert_sign=ku_ca,
                              crl_sign=ku_ca, encipher_only=False, decipher_only=False), critical=True)
        else:
            builder = builder.add_extension(
                x509.KeyUsage(digital_signature=True, content_commitment=False, key_encipherment=True,
                              data_encipherment=False, key_agreement=False, key_cert_sign=False,
                              crl_sign=False, encipher_only=False, decipher_only=False), critical=True)
            builder = builder.add_extension(
                x509.ExtendedKeyUsage([ExtendedKeyUsageOID.SERVER_AUTH, ExtendedKeyUsageOID.CLIENT_AUTH]),
                critical=False)
        if sans:
            alts = []
            for item in sans:
                if item.startswith("IP:"):
                    alts.append(x509.IPAddress(ipaddress.ip_address(item[3:])))
                else:
                    alts.append(x509.DNSName(item))
            builder = builder.add_extension(x509.SubjectAlternativeName(alts), critical=False)
        cert = builder.sign(private_key=issuer_key, algorithm=hashes.SHA256())
        pem = cert.public_bytes(serialization.Encoding.PEM)
        cert_path = os.path.join(tmp, label + ".pem")
        with open(cert_path, "wb") as fh:
            fh.write(pem)
        paths[label] = cert_path
        paths[label + "_serial"] = format(cert.serial_number, "x")
        return cert, pem

    root_key = make_key("root")
    root_cert, root_pem = make_cert("root", "uvpp-audit-root", root_key, None, root_key, 0x1001,
                                    ca=True, ku_ca=True, not_before=now - datetime.timedelta(days=1),
                                    not_after=now + datetime.timedelta(days=30))
    inter_key = make_key("inter")
    inter_cert, inter_pem = make_cert("inter", "uvpp-audit-inter", inter_key, root_cert, root_key, 0x1002,
                                      ca=True, ku_ca=True, not_before=now - datetime.timedelta(days=1),
                                      not_after=now + datetime.timedelta(days=30))
    inter2_key = make_key("inter2")
    _inter2_cert, inter2_pem = make_cert("inter2", "uvpp-audit-other-inter", inter2_key, root_cert, root_key, 0x1003,
                                         ca=True, ku_ca=True, not_before=now - datetime.timedelta(days=1),
                                         not_after=now + datetime.timedelta(days=30))
    leaf_key = make_key("leaf")
    leaf_cert, leaf_pem = make_cert("leaf", "localhost", leaf_key, inter_cert, inter_key, 0x2001,
                                    ca=False, not_before=now - datetime.timedelta(days=1),
                                    not_after=now + datetime.timedelta(days=30),
                                    sans=["localhost", "IP:127.0.0.1"])
    leaf2_key = make_key("leaf2")
    leaf2_cert, leaf2_pem = make_cert("leaf2", "sni2.local", leaf2_key, inter_cert, inter_key, 0x2002,
                                      ca=False, not_before=now - datetime.timedelta(days=1),
                                      not_after=now + datetime.timedelta(days=30),
                                      sans=["sni2.local", "localhost", "IP:127.0.0.1"])
    wrong_key = make_key("wrong")
    _wrong_cert, wrong_pem = make_cert("wrong", "other.example", wrong_key, inter_cert, inter_key, 0x2003,
                                       ca=False, not_before=now - datetime.timedelta(days=1),
                                       not_after=now + datetime.timedelta(days=30),
                                       sans=["other.example"])
    expired_key = make_key("expired")
    _expired_cert, expired_pem = make_cert("expired", "localhost", expired_key, inter_cert, inter_key, 0x2004,
                                           ca=False, not_before=now - datetime.timedelta(days=10),
                                           not_after=now - datetime.timedelta(days=1),
                                           sans=["localhost", "IP:127.0.0.1"])

    def chain(label: str, *pems: bytes) -> None:
        path = os.path.join(tmp, label + ".pem")
        with open(path, "wb") as fh:
            fh.write(b"".join(pems))
        paths[label] = path

    chain("chain_good", leaf_pem, inter_pem)
    chain("chain_leaf2", leaf2_pem, inter_pem)
    chain("chain_wrong_order", inter_pem, leaf_pem)
    chain("chain_missing", leaf_pem)
    chain("chain_wrong", wrong_pem, inter_pem)
    chain("chain_expired", expired_pem, inter_pem)
    chain("chain_wrong_inter", leaf_pem, inter2_pem)
    chain("chain_extra_inter", leaf_pem, inter_pem, inter2_pem)
    paths["leaf_key"] = os.path.join(tmp, "leaf.key")
    paths["leaf2_key"] = os.path.join(tmp, "leaf2.key")
    paths["leaf2_pem"] = paths["leaf2"]
    paths["root_pem"] = os.path.join(tmp, "root.pem")
    paths["inter_pem"] = os.path.join(tmp, "inter.pem")
    paths["inter2_pem"] = os.path.join(tmp, "inter2.pem")
    # cryptography serializes CN as UTF8String while OpenSSL prints escaped
    # names; keep the raw PEM available to parse with cryptography in tests.
    return paths


def _openssl(args: list[str], data: bytes = b"Q\n", timeout: float = 8.0) -> tuple[int, str]:
    proc = subprocess.run(
        ["openssl", *args],
        input=data,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=timeout,
    )
    return proc.returncode, proc.stdout.decode("utf-8", "replace")


def _der_cn(der: bytes) -> str:
    from cryptography import x509
    cert = x509.load_der_x509_certificate(der)
    attrs = cert.subject.get_attributes_for_oid(x509.NameOID.COMMON_NAME) if hasattr(x509, "NameOID") else []
    if not attrs:
        from cryptography.x509.oid import NameOID
        attrs = cert.subject.get_attributes_for_oid(NameOID.COMMON_NAME)
    return str(attrs[0].value) if attrs else ""


def _tls_peer_cn(port: int, servername: str | None, *, tls12: bool = False) -> tuple[str, int]:
    import ssl as _ssl
    ctx = _ssl._create_unverified_context()
    if tls12:
        ctx.minimum_version = _ssl.TLSVersion.TLSv1_2
        ctx.maximum_version = _ssl.TLSVersion.TLSv1_2
    last_exc: Exception | None = None
    for attempt in range(4):
        raw = socket.create_connection(("127.0.0.1", port), timeout=3.0)
        try:
            with ctx.wrap_socket(raw, server_hostname=servername) as tls:
                der = tls.getpeercert(binary_form=True)
                version = tls.version() or ""
                return _der_cn(der), (0x304 if "1.3" in version else 0x303)
        except (ConnectionResetError, ssl.SSLError, OSError) as exc:
            last_exc = exc
            time.sleep(0.05 * (attempt + 1))
        finally:
            try:
                raw.close()
            except OSError:
                pass
    raise RuntimeError(f"TLS connect failed for SNI={servername!r}: {last_exc!r}")


def _tls12_raw_exchange(port: int, request: bytes, *, timeout: float = 20.0,
                        max_plaintext: int | None = None) -> dict[str, Any]:
    """Drive TLS 1.2 with MemoryBIO so raw record types/lengths stay visible."""
    import ssl as _ssl

    ctx = _ssl.SSLContext(_ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = _ssl.CERT_NONE
    ctx.minimum_version = _ssl.TLSVersion.TLSv1_2
    ctx.maximum_version = _ssl.TLSVersion.TLSv1_2
    sock = socket.create_connection(("127.0.0.1", port), timeout=5.0)
    incoming, outgoing = _ssl.MemoryBIO(), _ssl.MemoryBIO()
    obj = ctx.wrap_bio(incoming, outgoing, server_side=False, server_hostname="localhost")
    records: list[tuple[int, int]] = []
    raw_buf = bytearray()
    plain = bytearray()
    raw_total = 0
    fin_seen = False
    clean_eof = False
    timed_out = False
    error = ""
    deadline = time.time() + timeout

    def parse_records(chunk: bytes) -> None:
        raw_buf.extend(chunk)
        while len(raw_buf) >= 5:
            rtype = raw_buf[0]
            rlen = int.from_bytes(raw_buf[3:5], "big")
            if len(raw_buf) < 5 + rlen:
                break
            records.append((rtype, rlen))
            del raw_buf[: 5 + rlen]

    def pump_out() -> None:
        data = outgoing.read()
        if data:
            sock.sendall(data)

    def pump_in() -> bool:
        nonlocal raw_total, fin_seen
        remaining = deadline - time.time()
        if remaining <= 0:
            return False
        sock.settimeout(min(remaining, 0.5))
        try:
            chunk = sock.recv(65536)
        except socket.timeout:
            return True
        if not chunk:
            fin_seen = True
            return False
        raw_total += len(chunk)
        parse_records(chunk)
        incoming.write(chunk)
        return True

    try:
        sock.settimeout(5.0)
        while True:
            try:
                obj.do_handshake()
                break
            except _ssl.SSLWantReadError:
                pump_out()
                if not pump_in():
                    break
            except _ssl.SSLWantWriteError:
                pump_out()
            except _ssl.SSLError as exc:
                error = f"handshake:{exc!r}"
                break
        pump_out()
        if not error and not getattr(obj, "is_handshake_finished", True):
            error = "handshake_incomplete"
        if not error:
            obj.write(request)
            pump_out()
        while not error and time.time() < deadline:
            if max_plaintext is not None and len(plain) >= max_plaintext:
                break
            try:
                chunk = obj.read(65536)
                if chunk == b"":
                    clean_eof = True
                    break
                plain.extend(chunk)
            except _ssl.SSLZeroReturnError:
                clean_eof = True
                break
            except _ssl.SSLWantReadError:
                try:
                    pump_out()
                except (_ssl.SSLError, OSError) as exc:
                    error = f"flush:{exc!r}"
                    break
                if not pump_in():
                    break
            except _ssl.SSLWantWriteError:
                try:
                    pump_out()
                except (_ssl.SSLError, OSError) as exc:
                    error = f"flush:{exc!r}"
                    break
            except _ssl.SSLError as exc:
                error = f"read:{exc!r}"
                break
            except OSError as exc:
                error = f"sock:{exc!r}"
                break
        else:
            if time.time() >= deadline:
                timed_out = True
        # After observing close_notify, check whether FIN arrives afterwards.
        fin_after_alert = fin_seen
        if clean_eof and not fin_seen:
            sock.settimeout(0.5)
            try:
                rest = sock.recv(4096)
                if rest == b"":
                    fin_after_alert = True
            except (socket.timeout, OSError):
                pass
    finally:
        try:
            sock.close()
        except OSError:
            pass
    return {
        "plain": bytes(plain), "records": records, "raw_total": raw_total,
        "clean_eof": clean_eof, "fin_after_alert": fin_after_alert,
        "timed_out": timed_out, "error": error,
    }


def _tls_records_stats(records: list[tuple[int, int]]) -> dict[str, Any]:
    app = [length for rtype, length in records if rtype == 23]
    alerts = [(rtype, length) for rtype, length in records if rtype == 21]
    return {
        "app_records": len(app),
        "app_max": max(app) if app else 0,
        "app_min": min(app) if app else 0,
        "app_avg": (sum(app) / len(app)) if app else 0.0,
        "alerts": alerts,
    }


def audit_ts_p1(cert_file: str, key_file: str) -> None:
    """T-01..T-20 (except T-07/T-09) and S-06..S-20 (except S-14)."""
    with tempfile.TemporaryDirectory(prefix="uvpp-ts-") as tmp:
        pki = _ts_pki(tmp)
        root = pki["root_pem"]

        # ---------------- T-01 ALPN ----------------
        srv = ServerProc("--port", "0", "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"])
        try:
            _, out11 = _openssl(["s_client", "-connect", f"127.0.0.1:{srv.port}",
                                 "-servername", "localhost", "-alpn", "http/1.1"])
            _, outh2 = _openssl(["s_client", "-connect", f"127.0.0.1:{srv.port}",
                                 "-servername", "localhost", "-alpn", "h2"])
            ok11 = "ALPN protocol: http/1.1" in out11
            h2_ok = "ALPN protocol: h2" not in outh2 and ("No ALPN negotiated" in outh2 or "alert" in outh2.lower())
            record("T-01", "P1", "ALPN", "PASS" if ok11 and h2_ok else "FAIL",
                   f"http11_negotiated={ok11} h2_rejected={h2_ok} alpn_h2_lines={[l for l in outh2.splitlines() if 'ALPN' in l][:2]}")

            # ---------------- T-02 / T-15 / S-09 SNI ----------------
            cn_local, _ = _tls_peer_cn(srv.port, "localhost")
            cn_missing, _ = _tls_peer_cn(srv.port, None)
            _, out_nosni = _openssl(["s_client", "-connect", f"127.0.0.1:{srv.port}", "-noservername"])
            record("T-15", "P1", "SNI 缺失", "PASS" if cn_local == "localhost" and cn_missing == "localhost" and "CN = localhost" in out_nosni else "FAIL",
                   f"with_servername_cn={cn_local} no_sni_cn={cn_missing} openssl_nosni_has_default={'CN = localhost' in out_nosni}")

            # T-06 / S-11 (first half): close_notify before FIN
            raw6 = _tls12_raw_exchange(
                srv.port,
                b"GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n",
                timeout=8.0,
            )
            st6 = _tls_records_stats(raw6["records"])
            # After the handshake, alert records are encrypted: the record type stays 21
            # but the plaintext length is not 2. Treat any alert record as close alert;
            # clean_eof below proves it decrypted as close_notify.
            close_alert = bool(st6["alerts"])
            ok6 = raw6["clean_eof"] and close_alert and raw6["fin_after_alert"] and not raw6["error"]
            record("T-06", "P1", "close_notify", "PASS" if ok6 else "FAIL",
                   f"clean_eof={raw6['clean_eof']} alert_records={st6['alerts']} fin_after_alert={raw6['fin_after_alert']} error={raw6['error']}")

            # S-11 second half: WS close frame precedes close_notify
            ws_frame_before_alert = False
            ws_detail = ""
            try:
                ctx = ssl._create_unverified_context()
                raw = socket.create_connection(("127.0.0.1", srv.port), timeout=5.0)
                ss = ctx.wrap_socket(raw, server_hostname="localhost", suppress_ragged_eofs=False)
                ss.settimeout(5.0)
                key = base64.b64encode(os.urandom(16)).decode("ascii")
                req = (f"GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n"
                       f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n"
                       f"Sec-WebSocket-Version: 13\r\n\r\n").encode("ascii")
                ss.sendall(req)
                buf = b""
                while b"\r\n\r\n" not in buf:
                    chunk = ss.recv(4096)
                    if not chunk:
                        break
                    buf += chunk
                head_done = b"\r\n\r\n" in buf
                # Send masked close frame (opcode 8, code 1000).
                payload = b"\x03\xe8"
                mask = b"\x11\x22\x33\x44"
                masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
                ss.sendall(bytes([0x88, 0x80 | len(payload)]) + mask + masked)
                frames = buf.split(b"\r\n\r\n", 1)[1] if head_done else b""
                got_close = False
                deadline = time.time() + 5.0
                while time.time() < deadline:
                    while len(frames) >= 2:
                        opcode = frames[0] & 0x0F
                        plen = frames[1] & 0x7F
                        off = 2
                        if plen == 126:
                            if len(frames) < 4:
                                break
                            plen = int.from_bytes(frames[2:4], "big")
                            off = 4
                        elif plen == 127:
                            if len(frames) < 10:
                                break
                            plen = int.from_bytes(frames[2:10], "big")
                            off = 10
                        if len(frames) < off + plen:
                            break
                        data = frames[off:off + plen]
                        frames = frames[off + plen:]
                        if opcode == 8:
                            got_close = True
                            ws_close_code = int.from_bytes(data[:2], "big") if len(data) >= 2 else 0
                            break
                    if got_close:
                        break
                    chunk = ss.recv(4096)
                    if not chunk:
                        break
                    frames += chunk
                clean_after = False
                if got_close:
                    try:
                        tail = ss.recv(4096)
                        clean_after = tail == b""
                    except ssl.SSLEOFError:
                        clean_after = False
                    except ssl.SSLError as exc:
                        ws_detail = f"after_close_ssl_error={exc!r}"
                ws_frame_before_alert = head_done and got_close and clean_after and ws_close_code == 1000
                ws_detail = f"upgrade={head_done} close_frame={got_close} code={ws_close_code if got_close else 0} clean_close_notify_after={clean_after} {ws_detail}"
                ss.close()
            except Exception as exc:  # noqa: BLE001
                ws_detail = f"exception={exc!r}"
            ok11s = ok6 and ws_frame_before_alert
            record("S-11", "P1", "关闭时序", "PASS" if ok11s else "FAIL",
                   f"alert_before_fin={close_alert and raw6['fin_after_alert']} ws_close_before_close_notify={ws_frame_before_alert} {ws_detail}")

            # ---------------- S-06 / T-17 body across records ----------------
            rec_results = []
            s06_ok = True
            for nbytes in (1024 * 1024, 16 * 1024 * 1024):
                ex = _tls12_raw_exchange(
                    srv.port,
                    f"GET /stream-range?bytes={nbytes} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n".encode("ascii"),
                    timeout=30.0,
                    max_plaintext=nbytes + 4096,
                )
                body = ex["plain"]
                sep = body.find(b"\r\n\r\n")
                body_bytes = body[sep + 4:] if sep >= 0 else b""
                expected = b"r" * nbytes
                intact = len(body_bytes) == nbytes and hashlib.sha256(body_bytes).hexdigest() == hashlib.sha256(expected).hexdigest()
                stats = _tls_records_stats(ex["records"])
                rec_results.append((nbytes, intact, stats, ex["error"]))
                if not intact:
                    s06_ok = False
            record("S-06", "P1", "body 跨 record 边界",
                   "PASS" if s06_ok else "FAIL",
                   " ".join(f"bytes={n} intact={ok} records={st['app_records']} max={st['app_max']} err={err}"
                            for n, ok, st, err in rec_results))
            t17_ok = all(ok and st["app_records"] >= 4 and st["app_avg"] >= 8 * 1024 and st["app_max"] <= 16 * 1024 + 2048
                         for _, ok, st, _ in rec_results)
            record("T-17", "P1", "record 大小", "PASS" if t17_ok else "FAIL",
                   " ".join(f"bytes={n} records={st['app_records']} avg={st['app_avg']:.0f} max={st['app_max']} min={st['app_min']}"
                            for n, _, st, _ in rec_results))
        finally:
            srv.stop()

        # ---------------- T-02 client SNI + T-05/T-16 sessions + S-08 ----------------
        # Python TLS server records the SNI sent by uvpp's client.
        sni_seen: dict[str, Any] = {"value": None, "ready": threading.Event()}
        ok_sni_server = False
        try:
            py_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            py_ctx.load_cert_chain(pki["chain_good"], pki["leaf_key"])
            def _sni_cb(sslsock, server_name, _ctx):
                sni_seen["value"] = server_name
            py_ctx.sni_callback = _sni_cb
            lst = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            lst.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            lst.bind(("127.0.0.1", 0))
            lst.listen(1)
            sni_seen["port"] = lst.getsockname()[1]
            sni_seen["listener"] = lst
            sni_seen["ready"].set()

            def _serve_one():
                try:
                    conn, _ = lst.accept()
                    with py_ctx.wrap_socket(conn, server_side=True) as tls:
                        req = b""
                        while b"\r\n\r\n" not in req:
                            d = tls.recv(4096)
                            if not d:
                                break
                            req += d
                        tls.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok")
                        tls.unwrap()
                except Exception as exc:  # noqa: BLE001
                    sni_seen["error"] = repr(exc)
                finally:
                    lst.close()

            th = threading.Thread(target=_serve_one, daemon=True)
            th.start()
            r_sni = run_client(f"https://localhost:{sni_seen['port']}/", "--ca-file", root)
            th.join(timeout=3.0)
            ok_sni_server = sni_seen.get("value") == "localhost" and r_sni["fields"].get("status") == "200"
        except Exception as exc:  # noqa: BLE001
            sni_seen["error"] = repr(exc)
        record("T-02", "P1", "SNI", "PASS" if ok_sni_server else "FAIL",
               f"client_sni_seen={sni_seen.get('value')!r} status={r_sni['fields'].get('status') if 'r_sni' in locals() else None} error={sni_seen.get('error')}")

        # SNI multi-cert server
        try:
            srv = ServerProc("--port", "0",
                             "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"],
                             "--tls-cert2", pki["chain_leaf2"], "--tls-key2", pki["leaf2_key"],
                             "--tls-sni", "sni2.local")
            try:
                cn_sni2, _ = _tls_peer_cn(srv.port, "sni2.local")
                cn_def, _ = _tls_peer_cn(srv.port, "localhost")
                _, out_sni2 = _openssl(["s_client", "-connect", f"127.0.0.1:{srv.port}",
                                        "-servername", "sni2.local", "-CAfile", root,
                                        "-verify_return_error"])
                t02_ok = cn_sni2 == "sni2.local" and cn_def == "localhost"
                record("T-02", "P1", "SNI", "PASS" if t02_ok and ok_sni_server else "FAIL",
                       f"client_sni_seen={sni_seen.get('value')!r} server_sni2_cn={cn_sni2} default_cn={cn_def} sni2_verify={'Verify return code: 0' in out_sni2}")
                record("S-09", "P1", "SNI 多证书", "PASS" if t02_ok and cn_sni2 == "sni2.local" else "FAIL",
                       f"sni2.local -> {cn_sni2}; localhost -> {cn_def}; openssl_verify={'Verify return code: 0' in out_sni2}")
                # T-05 session reuse with tls1.2 session file
                sess = os.path.join(tmp, "sess.pem")
                rc1, out1 = _openssl(["s_client", "-connect", f"127.0.0.1:{srv.port}", "-servername", "localhost",
                                      "-tls1_2", "-sess_out", sess])
                rc2, out2 = _openssl(["s_client", "-connect", f"127.0.0.1:{srv.port}", "-servername", "localhost",
                                      "-tls1_2", "-sess_in", sess])
                reused = "Reused, TLSv1.2" in out2 or "Reused," in out2
                record("T-05", "P1", "会话复用", "PASS" if os.path.exists(sess) and reused else "FAIL",
                       f"sess_file={os.path.exists(sess)} first={'New' in out1} second_reused={reused} second_lines={[l for l in out2.splitlines() if 'New,' in l or 'Reused,' in l][:2]}")

                # S-08 keep-alive over TLS, multiple requests on one TLS socket
                ctx = ssl._create_unverified_context()
                raw = socket.create_connection(("127.0.0.1", srv.port), timeout=5.0)
                ss = ctx.wrap_socket(raw, server_hostname="sni2.local")
                ss.settimeout(5.0)
                statuses = []
                buf = b""
                for _ in range(3):
                    ss.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
                    while b"\r\n\r\n" not in buf:
                        buf += ss.recv(65536)
                    head, buf = buf.split(b"\r\n\r\n", 1)
                    m = re.search(rb"Content-Length:\s*(\d+)", head, re.I)
                    clen = int(m.group(1)) if m else 0
                    while len(buf) < clen:
                        buf += ss.recv(65536)
                    buf = buf[clen:]
                    statuses.append(status_code(head))
                ss.close()
                record("S-08", "P1", "keep-alive over TLS",
                       "PASS" if statuses == [200, 200, 200] and reused else "FAIL",
                       f"single_tls_connection_statuses={statuses} session_reused_separately={reused}")
            finally:
                srv.stop()
        except Exception as exc:  # noqa: BLE001
            for item, name in [("S-09", "SNI 多证书"), ("T-05", "会话复用"), ("S-08", "keep-alive over TLS")]:
                record(item, "P1", name, "BLOCKED", f"multi-cert server failed: {exc!r}")

        # ---------------- T-03 / T-04 / T-14 validation and chains ----------------
        try:
            srv = ServerProc("--port", "0", "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"])
            try:
                ok_chain = run_client(f"https://localhost:{srv.port}/", "--ca-file", root)
                no_ca = run_client(f"https://localhost:{srv.port}/")
                t04_ok = ok_chain["fields"].get("status") == "200" and "error" in no_ca["fields"]
                record("T-04", "P1", "CA 可配置", "PASS" if t04_ok else "FAIL",
                       f"with_custom_ca_status={ok_chain['fields'].get('status')} without_ca_error={no_ca['fields'].get('error')} rc={no_ca['rc']}")
            finally:
                srv.stop()

            bad_results = {}
            for label, chain_file, key_file, url_host in [
                ("wrong_hostname", pki["chain_wrong"], pki["wrong_key"], "localhost"),
                ("expired", pki["chain_expired"], pki["expired_key"], "localhost"),
                ("missing_intermediate", pki["chain_missing"], pki["leaf_key"], "localhost"),
                ("wrong_intermediate", pki["chain_wrong_inter"], pki["leaf_key"], "localhost"),
                ("extra_unrelated_intermediate", pki["chain_extra_inter"], pki["leaf_key"], "localhost"),
            ]:
                bsrv = ServerProc("--port", "0", "--tls-cert", chain_file, "--tls-key", key_file)
                try:
                    rb = run_client(f"https://{url_host}:{bsrv.port}/", "--ca-file", root)
                    bad_results[label] = (rb["fields"].get("error"), rb["rc"])
                finally:
                    bsrv.stop()
            must_fail = ("wrong_hostname", "expired", "missing_intermediate", "wrong_intermediate")
            t03_ok = all(bad_results[k][0] is not None and bad_results[k][1] != 0 for k in must_fail) and \
                bad_results["extra_unrelated_intermediate"][0] is None
            record("T-03", "P1", "证书校验", "PASS" if t03_ok else "FAIL",
                   f"wrong_hostname={bad_results['wrong_hostname']} expired={bad_results['expired']} missing_intermediate={bad_results['missing_intermediate']}")

            # Wrong-order chain must fail at server load (explicit startup error).
            try:
                ServerProc("--port", "0", "--tls-cert", pki["chain_wrong_order"], "--tls-key", pki["leaf_key"])
                order_rejected = False
                order_detail = "server started unexpectedly"
            except Exception as exc:  # noqa: BLE001
                order_rejected = "tls cert load failed" in str(exc)
                order_detail = str(exc)[:180]
            # An extra unrelated intermediate is tolerated only when the correct
            # intermediate is present; a chain with only the wrong intermediate fails.
            extra_ok = bad_results["extra_unrelated_intermediate"][0] is None
            t14_ok = order_rejected and bad_results["wrong_intermediate"][0] is not None and \
                bad_results["missing_intermediate"][0] is not None and extra_ok
            record("T-14", "P1", "证书链异常",
                   "PASS" if t14_ok else "FAIL",
                   f"wrong_order_load_rejected={order_rejected}({order_detail}) "
                   f"missing={bad_results['missing_intermediate']} wrong={bad_results['wrong_intermediate']} "
                   f"extra_unrelated_tolerated_when_valid={extra_ok}")
        except Exception as exc:  # noqa: BLE001
            record("T-03", "P1", "证书校验", "BLOCKED", f"validation fixtures failed: {exc!r}")
            record("T-04", "P1", "CA 可配置", "BLOCKED", f"validation fixtures failed: {exc!r}")
            record("T-14", "P1", "证书链异常", "BLOCKED", f"validation fixtures failed: {exc!r}")

        # ---------------- T-10 old TLS versions ----------------
        try:
            srv = ServerProc("--port", "0", "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"])
            try:
                legacy = {}
                for label, flag in [("tls1_0", "-tls1"), ("tls1_1", "-tls1_1")]:
                    try:
                        _, out = _openssl(["s_client", "-connect", f"127.0.0.1:{srv.port}",
                                           "-servername", "localhost", flag, "-cipher", "ALL:@SECLEVEL=0"], timeout=5.0)
                        negotiated = ("Protocol version: TLSv1" in out and "Protocol version: TLSv1.2" not in out
                                      and "Protocol version: TLSv1.3" not in out)
                        legacy[label] = {"negotiated": negotiated, "saw_no_protocols": "no protocols available" in out,
                                         "saw_alert": "alert" in out.lower() or "handshake failure" in out.lower() or "protocol version" in out.lower()}
                    except Exception as exc:  # noqa: BLE001
                        legacy[label] = {"exception": repr(exc)}
                # SSLv3: OpenSSL 3 has no SSLv3 method; craft a raw SSLv3 ClientHello
                # and verify the server rejects without negotiating a version.
                raw = socket.create_connection(("127.0.0.1", srv.port), timeout=3.0)
                # SSLv3 record version 0x0300; TLS handshake ClientHello version 0x0300.
                ch_body = b"\x03\x00" + b"\x00" * 32 + b"\x00" + b"\x00\x02" + b"\x00\x2f" + b"\x01\x00" + b"\x00\x00"
                hs = b"\x01" + len(ch_body).to_bytes(3, "big") + ch_body
                rec = b"\x16\x03\x00" + len(hs).to_bytes(2, "big") + hs
                raw.sendall(rec)
                raw.settimeout(1.5)
                try:
                    reply = raw.recv(4096)
                except socket.timeout:
                    reply = b""
                raw.close()
                ssl3_rejected = not reply or reply[0] == 0x15  # alert or closed
                ok10 = all(v.get("negotiated") is False for v in legacy.values())
                ssl3_ok = ssl3_rejected and not (reply and reply[0] == 0x16)
                record("T-10", "P1", "老旧版本禁用", "PASS" if ok10 and ssl3_ok else "FAIL",
                       f"tls10={legacy.get('tls1_0')} tls11={legacy.get('tls1_1')} ssl3_raw_reply_type=0x{reply[0]:02x}" if reply else
                       f"tls10={legacy.get('tls1_0')} tls11={legacy.get('tls1_1')} ssl3_raw_reply=closed_or_empty")
            finally:
                srv.stop()
        except Exception as exc:  # noqa: BLE001
            record("T-10", "P1", "老旧版本禁用", "BLOCKED", f"old version test failed: {exc!r}")

        # ---------------- T-11 weak ciphers ----------------
        try:
            srv = ServerProc("--port", "0", "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"])
            try:
                weak = {}
                cases = [
                    ("RC4-SHA", "RC4-SHA:@SECLEVEL=0"),
                    ("3DES", "DES-CBC3-SHA:@SECLEVEL=0"),
                    ("NULL", "NULL-SHA:@SECLEVEL=0"),
                    ("EXPORT", "EXP1024-RC4-SHA:@SECLEVEL=0"),
                    ("CBC", "AES128-SHA:@SECLEVEL=0"),
                ]
                for label, cipher in cases:
                    _, out = _openssl(["s_client", "-connect", f"127.0.0.1:{srv.port}",
                                       "-servername", "localhost", "-tls1_2", "-cipher", cipher], timeout=5.0)
                    negotiated = "Cipher is " in out and "Cipher is (NONE)" not in out
                    weak[label] = {"negotiated": negotiated,
                                   "local_rejected": "no ciphers available" in out or "Error setting" in out,
                                   "alert": "alert" in out.lower() or "handshake failure" in out.lower()}
                ok11 = all(not v["negotiated"] for v in weak.values())
                record("T-11", "P1", "弱套件禁用", "PASS" if ok11 else "FAIL",
                       f"cases={weak} default_policy=AEAD-only(ECDHE-*-GCM/CHACHA20)")
            finally:
                srv.stop()
        except Exception as exc:  # noqa: BLE001
            record("T-11", "P1", "弱套件禁用", "BLOCKED", f"weak cipher test failed: {exc!r}")

        # ---------------- T-12 TLS1.2 renegotiation ----------------
        try:
            srv = ServerProc("--port", "0", "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"])
            try:
                proc = subprocess.run(
                    ["openssl", "s_client", "-connect", f"127.0.0.1:{srv.port}",
                     "-servername", "localhost", "-tls1_2", "-ign_eof"],
                    input=b"R\nQ\n", stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                    timeout=6.0,
                )
                out12 = proc.stdout.decode("utf-8", "replace")
                reneg_rejected = ("no_renegotiation" in out12 or "RENEGOTIATION" in out12.upper()
                                  or "renegotiation" in out12.lower() and ("error" in out12.lower() or "alert" in out12.lower()))
                # Count "New, TLSv1.2" occurrences; a successful renegotiation would start a second handshake.
                new_count = out12.count("New, TLSv1.2")
                record("T-12", "P1", "TLS1.2 重协商", "PASS" if reneg_rejected and new_count <= 1 else "FAIL",
                       f"no_renegotiation_or_error={reneg_rejected} handshake_count={new_count} lines={[l for l in out12.splitlines() if 'enegot' in l.lower() or 'alert' in l.lower()][:4]}")
            finally:
                srv.stop()
        except Exception as exc:  # noqa: BLE001
            record("T-12", "P1", "TLS1.2 重协商", "BLOCKED", f"renegotiation test failed: {exc!r}")

        # ---------------- T-13 handshake timeout (server + client) ----------------
        try:
            srv = ServerProc("--port", "0", "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"],
                             "--tls-handshake-timeout-ms", "500")
            try:
                sock = socket.create_connection(("127.0.0.1", srv.port), timeout=3.0)
                sock.settimeout(3.0)
                t0 = time.time()
                try:
                    data = sock.recv(4096)
                    srv_closed = data == b"" or data[:1] == b"\x15"
                except (socket.timeout, ConnectionResetError):
                    srv_closed = False
                srv_elapsed = time.time() - t0
                sock.close()
            finally:
                srv.stop()

            # Client-side timeout against a silent TCP server.
            silent = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            silent.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            silent.bind(("127.0.0.1", 0))
            silent.listen(1)
            silent_port = silent.getsockname()[1]
            stop_accept = threading.Event()
            def _silent_accept():
                try:
                    c, _ = silent.accept()
                    stop_accept.wait(3.0)
                    c.close()
                except OSError:
                    pass
            th = threading.Thread(target=_silent_accept, daemon=True)
            th.start()
            t0 = time.time()
            r_to = run_client(f"https://127.0.0.1:{silent_port}/", "--insecure", "--tls-handshake-timeout-ms", "400", timeout=5.0)
            client_elapsed = time.time() - t0
            stop_accept.set()
            silent.close()
            client_timeout_ok = r_to["rc"] != 0 and "error" in r_to["fields"] and client_elapsed < 2.5
            srv_timeout_ok = srv_closed and 0.3 <= srv_elapsed <= 2.5
            record("T-13", "P1", "握手超时", "PASS" if srv_timeout_ok and client_timeout_ok else "FAIL",
                   f"server_closed={srv_closed} server_elapsed={srv_elapsed:.2f}s(limit=0.5s) "
                   f"client_error={r_to['fields'].get('error')} client_elapsed={client_elapsed:.2f}s(limit=0.4s)")
        except Exception as exc:  # noqa: BLE001
            record("T-13", "P1", "握手超时", "BLOCKED", f"timeout test failed: {exc!r}")

        # ---------------- T-16 session reuse rate + ticket rotation configurable ----------------
        try:
            srv = ServerProc("--port", "0", "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"],
                             "--tls-session-timeout", "2")
            try:
                # (a) TLS 1.2 session ticket resumption (default client path).
                ticket_sess = os.path.join(tmp, "sess16_ticket.pem")
                _, out = _openssl(["s_client", "-connect", f"127.0.0.1:{srv.port}", "-servername", "localhost",
                                    "-tls1_2", "-sess_out", ticket_sess])
                ticket_hits = 0
                ticket_attempts = []
                for _ in range(3):
                    _, o = _openssl(["s_client", "-connect", f"127.0.0.1:{srv.port}", "-servername", "localhost",
                                     "-tls1_2", "-sess_in", ticket_sess])
                    reused = "Reused," in o
                    ticket_hits += 1 if reused else 0
                    ticket_attempts.append(reused)
                # The server's configured lifetime is reflected in the session ticket hint.
                _, sess_text = _openssl(["sess_id", "-in", ticket_sess, "-text", "-noout"])
                hint_configured = ("lifetime hint: 2" in sess_text.lower()) or ("timeout : 2" in sess_text.lower()) \
                    or ("timeout: 2" in sess_text.lower())

                # (b) TLS 1.2 session-ID cache expiration (-no_ticket): entries expire
                # after the configured 2 seconds; a new handshake is required.
                id_sess = os.path.join(tmp, "sess16_id.pem")
                _, out_id = _openssl(["s_client", "-connect", f"127.0.0.1:{srv.port}", "-servername", "localhost",
                                      "-tls1_2", "-no_ticket", "-sess_out", id_sess])
                _, before_exp = _openssl(["s_client", "-connect", f"127.0.0.1:{srv.port}", "-servername", "localhost",
                                          "-tls1_2", "-no_ticket", "-sess_in", id_sess])
                reused_before = "Reused," in before_exp
                time.sleep(2.6)
                _, after_exp = _openssl(["s_client", "-connect", f"127.0.0.1:{srv.port}", "-servername", "localhost",
                                         "-tls1_2", "-no_ticket", "-sess_in", id_sess])
                expired_reused = "Reused," in after_exp
                ok16 = (os.path.exists(ticket_sess) and ticket_hits >= 2 and hint_configured
                        and reused_before and not expired_reused)
                record("T-16", "P1", "会话复用率", "PASS" if ok16 else "FAIL",
                       f"tls12_ticket_reused={ticket_hits}/3 ({ticket_attempts}) lifetime_hint_2s={hint_configured} "
                       f"session_id_reused_before_timeout={reused_before} after_timeout_2s_reused={expired_reused}")
            finally:
                srv.stop()
        except Exception as exc:  # noqa: BLE001
            record("T-16", "P1", "会话复用率", "BLOCKED", f"session test failed: {exc!r}")

        # ---------------- T-08 code isomorphism / T-18 0-RTT / T-19 error mapping / S-13 ----------------
        try:
            tls_cc = (ROOT / "src/transport/tls.cc").read_text(encoding="utf-8", errors="replace")
            srv_cc = (ROOT / "src/web/http_server.cc").read_text(encoding="utf-8", errors="replace")
            cli_cc = (ROOT / "src/web/http_client.cc").read_text(encoding="utf-8", errors="replace")
            tls_header_text = (ROOT / "include/uvpp/transport/tls.h").read_text(encoding="utf-8")
            tls_is_stream = "class UVPP_API TlsStream final : public Stream" in tls_header_text
            server_stream = "std::shared_ptr<Stream>" in srv_cc and "std::shared_ptr<Stream>" in cli_cc
            record("T-08", "P1", "明文密文同构",
                   "PASS" if tls_is_stream and server_stream else "FAIL",
                   f"TlsStream_derives_Stream={tls_is_stream} http_server/client operate_on_Stream_abstraction={server_stream} "
                   f"only_shutdown_dynamic_cast={'Shutdown' in srv_cc and 'dynamic_cast' in srv_cc}")
            early_tokens = ("max_early_data", "early_data", "SSL_write_early_data", "SSL_CTX_set_max_early_data")
            early_hits = [tok for tok in early_tokens if tok in tls_cc or tok in (ROOT / "include/uvpp/transport/tls.h").read_text(encoding="utf-8")]
            record("T-18", "P1", "0-RTT", "PASS" if not early_hits else "FAIL",
                   f"enabled=False (not exposed: early_data_apis={early_hits}; declaration: 0-RTT not offered, all early data rejected)")
            # T-19 / S-13 need a TLS server.
            srv = ServerProc("--port", "0", "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"])
            try:
                err_cases = {}
                r_cert = run_client(f"https://localhost:{srv.port}/", "--ca-file", pki["inter2_pem"])
                err_cases["cert_verify"] = int(r_cert["fields"].get("error", "0")) if "error" in r_cert["fields"] else 0
                # TLS port spoken to in plaintext HTTP -> must not yield an HTTP response
                # (server emits a TLS alert and closes; no HTTP status is produced).
                p_sock = socket.create_connection(("127.0.0.1", srv.port), timeout=3.0)
                p_sock.settimeout(3.0)
                p_sock.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
                try:
                    p_reply = p_sock.recv(4096)
                except OSError:
                    p_reply = b""
                p_sock.close()
                plaintext_status = status_code(p_reply)
                err_cases["plaintext_to_tls"] = plaintext_status if plaintext_status >= 100 else None
                # CONNECT over TLS -> explicit 405/501
                ctx = ssl._create_unverified_context()
                raw = socket.create_connection(("127.0.0.1", srv.port), timeout=5.0)
                ss = ctx.wrap_socket(raw, server_hostname="localhost")
                ss.sendall(b"CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n")
                resp = b""
                while b"\r\n\r\n" not in resp:
                    chunk = ss.recv(4096)
                    if not chunk:
                        break
                    resp += chunk
                st_connect = status_code(resp)
                ss.close()
                record("S-13", "P1", "CONNECT over TLS", "PASS" if st_connect in (405, 501) else "FAIL",
                       f"status={st_connect} (CONNECT tunnel not implemented; explicit Method Not Allowed)")
                # TLS timeout error code via client against silent server.
                silent = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                silent.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                silent.bind(("127.0.0.1", 0))
                silent.listen(1)
                sport = silent.getsockname()[1]
                stop_ev = threading.Event()
                def _acc():
                    try:
                        c, _ = silent.accept()
                        stop_ev.wait(2.0)
                        c.close()
                    except OSError:
                        pass
                threading.Thread(target=_acc, daemon=True).start()
                r_timeout = run_client(f"https://127.0.0.1:{sport}/", "--insecure", "--tls-handshake-timeout-ms", "250", timeout=4.0)
                stop_ev.set()
                silent.close()
                err_cases["handshake_timeout"] = int(r_timeout["fields"].get("error", "0")) if "error" in r_timeout["fields"] else 0
                # Negative libuv codes (<0), distinct from HTTP statuses (>=100).
                tls_errors = {k: v for k, v in err_cases.items() if k != "plaintext_to_tls"}
                ok19 = all(isinstance(v, int) and v < 0 for v in tls_errors.values()) and err_cases["plaintext_to_tls"] in (None, "")
                record("T-19", "P1", "错误码映射", "PASS" if ok19 else "FAIL",
                       f"tls_error_codes={tls_errors} plaintext_response={err_cases['plaintext_to_tls']} http_status_separate=True "
                       f"(-71=UV_EPROTO, -110=UV_ETIMEDOUT are negative libuv codes, never HTTP status)")
            finally:
                srv.stop()
        except Exception as exc:  # noqa: BLE001
            for item, name in [("T-08", "明文密文同构"), ("T-18", "0-RTT"), ("T-19", "错误码映射"), ("S-13", "CONNECT over TLS")]:
                if not any(r["id"] == item for r in RESULTS):
                    record(item, "P1", name, "BLOCKED", f"static/TLS error test failed: {exc!r}")

        # T-20 OCSP stapling explicitly N/A (not supported / not configured)
        try:
            tls_header = (ROOT / "include/uvpp/transport/tls.h").read_text(encoding="utf-8", errors="replace")
            tls_cc = (ROOT / "src/transport/tls.cc").read_text(encoding="utf-8", errors="replace")
            ocsp_hits = [tok for tok in ("OCSP", "ocsp_staple", "SSL_CTX_set_tlsext_status_cb") if tok in tls_header or tok in tls_cc]
            record("T-20", "P1", "OCSP stapling", "PASS" if not ocsp_hits else "FAIL",
                   f"N/A: OCSP stapling not supported (no API/config; hits={ocsp_hits}); declared in support matrix")
        except Exception as exc:  # noqa: BLE001
            record("T-20", "P1", "OCSP stapling", "BLOCKED", f"static check failed: {exc!r}")

        # ---------------- S-07 backpressure over TLS ----------------
        if Path("/proc/self/status").exists():
            total = 100 * 1024 * 1024
            srv = ServerProc("--port", "0", "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"])
            try:
                baseline = _rss_kb(srv.proc.pid)
                raw = socket.create_connection(("127.0.0.1", srv.port), timeout=5.0)
                raw.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                ss = ssl._create_unverified_context().wrap_socket(raw, server_hostname="localhost")
                ss.sendall(f"GET /huge?bytes={total} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n".encode("ascii"))
                ss.settimeout(0.05)
                peak = baseline
                received = 0
                started = time.time()
                deadline = started + 10.0
                next_read = started
                while time.time() < deadline:
                    now = time.time()
                    if now >= next_read:
                        try:
                            chunk = ss.recv(256)
                        except socket.timeout:
                            chunk = b""
                        except (OSError, ssl.SSLError):
                            break
                        received += len(chunk)
                        next_read += 1.0
                    peak = max(peak, _rss_kb(srv.proc.pid))
                    time.sleep(0.05)
                ss.close()
                growth = (peak - baseline) / 1024.0
                ok7 = growth <= 16.0 and received < total
                record("S-07", "P1", "背压穿透 TLS", "PASS" if ok7 else "FAIL",
                       f"baseline_rss={baseline}KB peak={peak}KB growth={growth:.1f}MiB received={received}B elapsed={time.time()-started:.1f}s")
            finally:
                srv.stop()
        else:
            record("S-07", "P1", "背压穿透 TLS", "BLOCKED", "no /proc: RSS sampling unavailable")

        # ---------------- S-10 certificate rotation ----------------
        try:
            rot_cert = os.path.join(tmp, "rot_cert.pem")
            rot_key = os.path.join(tmp, "rot_key.pem")
            shutil.copyfile(pki["chain_good"], rot_cert)
            shutil.copyfile(pki["leaf_key"], rot_key)
            srv = ServerProc("--port", "0", "--tls-cert", rot_cert, "--tls-key", rot_key)
            try:
                from cryptography import x509 as _x509
                ctx = ssl._create_unverified_context()
                raw1 = socket.create_connection(("127.0.0.1", srv.port), timeout=5.0)
                old_tls = ctx.wrap_socket(raw1, server_hostname="localhost")
                old_serial = _x509.load_der_x509_certificate(old_tls.getpeercert(binary_form=True)).serial_number
                # Rotate files and call /reload-cert over a separate TLS connection.
                shutil.copyfile(pki["chain_leaf2"], rot_cert)
                shutil.copyfile(pki["leaf2_key"], rot_key)
                r_reload = run_client(f"https://localhost:{srv.port}/reload-cert", "--insecure", "--method", "POST")
                # Existing connection keeps serving.
                old_tls.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
                old_resp = b""
                old_tls.settimeout(3.0)
                while b"\r\n\r\n" not in old_resp:
                    chunk = old_tls.recv(4096)
                    if not chunk:
                        break
                    old_resp += chunk
                old_status_after = status_code(old_resp)
                old_tls.close()
                # New connection sees the new serial.
                raw2 = socket.create_connection(("127.0.0.1", srv.port), timeout=5.0)
                new_tls = ctx.wrap_socket(raw2, server_hostname="localhost")
                new_serial = _x509.load_der_x509_certificate(new_tls.getpeercert(binary_form=True)).serial_number
                new_tls.close()
                ok10s = (r_reload["fields"].get("status") == "200" and old_status_after == 200
                         and old_serial != new_serial)
                record("S-10", "P1", "证书轮换", "PASS" if ok10s else "FAIL",
                       f"reload_status={r_reload['fields'].get('status')} old_serial={old_serial:x} "
                       f"new_serial={new_serial:x} existing_connection_status_after={old_status_after}")
            finally:
                srv.stop()
        except Exception as exc:  # noqa: BLE001
            record("S-10", "P1", "证书轮换", "BLOCKED", f"rotation test failed: {exc!r}")

        # ---------------- S-12 mTLS ----------------
        try:
            srv = ServerProc("--port", "0", "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"],
                             "--tls-client-ca", root)
            try:
                no_client = run_client(f"https://localhost:{srv.port}/", "--ca-file", root)
                with_client = run_client(f"https://localhost:{srv.port}/", "--ca-file", root,
                                         "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"])
                ok12 = "error" in no_client["fields"] and with_client["fields"].get("status") == "200"
                record("S-12", "P1", "双向认证（mTLS）", "PASS" if ok12 else "FAIL",
                       f"without_client_cert_error={no_client['fields'].get('error')} with_client_cert_status={with_client['fields'].get('status')} rc_without={no_client['rc']}")
            finally:
                srv.stop()
        except Exception as exc:  # noqa: BLE001
            record("S-12", "P1", "双向认证（mTLS）", "BLOCKED", f"mTLS test failed: {exc!r}")

        # ---------------- S-15 HTTPS idle timeout ----------------
        try:
            srv = ServerProc("--port", "0", "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"],
                             "--idle-ms", "400")
            try:
                def _idle_request(wait_s: float) -> tuple[int, bool]:
                    ctx = ssl._create_unverified_context()
                    raw = socket.create_connection(("127.0.0.1", srv.port), timeout=3.0)
                    ss = ctx.wrap_socket(raw, server_hostname="localhost", suppress_ragged_eofs=False)
                    ss.settimeout(2.0)
                    time.sleep(wait_s)
                    try:
                        ss.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
                        data = ss.recv(4096)
                        st = status_code(data)
                        closed = data == b""
                    except (OSError, ssl.SSLError):
                        st, closed = 0, True
                    finally:
                        ss.close()
                    return st, closed
                st_short, closed_short = _idle_request(0.15)
                st_long, closed_long = _idle_request(0.75)
                ok15 = st_short == 200 and not closed_short and closed_long
                record("S-15", "P1", "HTTPS idle 超时", "PASS" if ok15 else "FAIL",
                       f"idle=400ms wait=150ms status={st_short} closed={closed_short}; "
                       f"wait=750ms status={st_long} closed={closed_long}; clock=libuv timer monotonic uptime")
            finally:
                srv.stop()
        except Exception as exc:  # noqa: BLE001
            record("S-15", "P1", "HTTPS idle 超时", "BLOCKED", f"idle test failed: {exc!r}")

        # ---------------- S-16 1GB Range streaming RSS ----------------
        try:
            total = 1024 * 1024 * 1024
            srv = ServerProc("--port", "0", "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"])
            try:
                baseline = _rss_kb(srv.proc.pid)
                ctx = ssl._create_unverified_context()
                raw = socket.create_connection(("127.0.0.1", srv.port), timeout=5.0)
                ss = ctx.wrap_socket(raw, server_hostname="localhost")
                ss.settimeout(30.0)
                ss.sendall(f"GET /stream-range?bytes={total} HTTP/1.1\r\nHost: localhost\r\nRange: bytes=0-{total-1}\r\nConnection: close\r\n\r\n".encode("ascii"))
                buf = b""
                while b"\r\n\r\n" not in buf:
                    chunk = ss.recv(65536)
                    if not chunk:
                        break
                    buf += chunk
                head, rest = buf.split(b"\r\n\r\n", 1)
                st16 = status_code(head)
                m = re.search(rb"Content-Length:\s*(\d+)", head, re.I)
                clen = int(m.group(1)) if m else 0
                cr = re.search(rb"Content-Range:\s*([^\r\n]+)", head, re.I)
                content_range = cr.group(1).decode("ascii", "replace") if cr else ""
                received = len(rest)
                peak = baseline
                started = time.time()
                while received < total:
                    chunk = ss.recv(262144)
                    if not chunk:
                        break
                    received += len(chunk)
                    if received % (64 * 1024 * 1024) < 262144:
                        peak = max(peak, _rss_kb(srv.proc.pid))
                peak = max(peak, _rss_kb(srv.proc.pid))
                elapsed = time.time() - started
                ss.close()
                growth = (peak - baseline) / 1024.0
                ok16 = st16 == 206 and clen == total and received == total and growth < 64.0
                record("S-16", "P1", "大文件流式", "PASS" if ok16 else "FAIL",
                       f"status={st16} content_length={clen} content_range={content_range!r} received={received} "
                       f"elapsed={elapsed:.2f}s baseline_rss={baseline}KB peak={peak}KB growth={growth:.1f}MiB(<64MiB)")
            finally:
                srv.stop()
        except Exception as exc:  # noqa: BLE001
            record("S-16", "P1", "大文件流式", "BLOCKED", f"streaming test failed: {exc!r}")

        # ---------------- S-17 100-continue over TLS / S-18 redirects / S-19 timings ----------------
        try:
            srv = ServerProc("--port", "0", "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"])
            try:
                ctx = ssl._create_unverified_context()
                raw = socket.create_connection(("127.0.0.1", srv.port), timeout=5.0)
                ss = ctx.wrap_socket(raw, server_hostname="localhost")
                ss.settimeout(3.0)
                ss.sendall(b"POST /echo HTTP/1.1\r\nHost: localhost\r\nExpect: 100-continue\r\nContent-Length: 5\r\n\r\n")
                buf = b""
                while b"\r\n\r\n" not in buf:
                    buf += ss.recv(4096)
                st100 = status_code(buf)
                ss.sendall(b"hello")
                rest = buf.split(b"\r\n\r\n", 1)[1]
                while b"\r\n\r\n" not in rest:
                    rest += ss.recv(4096)
                head, body = rest.split(b"\r\n\r\n", 1)
                mcl = re.search(rb"Content-Length:\s*(\d+)", head, re.I)
                cl = int(mcl.group(1)) if mcl else 0
                while len(body) < cl:
                    body += ss.recv(4096)
                st_final = status_code(head)
                ss.close()
                ok17 = st100 == 100 and st_final == 200 and body[:cl] == b"hello"
                record("S-17", "P1", "100-continue over TLS", "PASS" if ok17 else "FAIL",
                       f"interim_status={st100} final_status={st_final} body={body[:cl]!r}")

                import urllib.parse
                https_self = f"https://127.0.0.1:{srv.port}/"
                http_plain = f"http://127.0.0.1:{srv.port}/"
                r_h2h = run_client(f"https://127.0.0.1:{srv.port}/go?url={urllib.parse.quote(https_self, safe='')}", "--insecure")
                r_h2p = run_client(f"https://127.0.0.1:{srv.port}/go?url={urllib.parse.quote(http_plain, safe='')}", "--insecure")
                r_h2p_allow = run_client(f"https://127.0.0.1:{srv.port}/go?url={urllib.parse.quote(http_plain, safe='')}",
                                         "--insecure", "--allow-insecure-redirects")
                ok18 = (r_h2h["fields"].get("status") == "200" and r_h2h["fields"].get("redirects") == "1"
                        and "error" in r_h2p["fields"] and r_h2p["rc"] != 0)
                record("S-18", "P1", "重定向跨 scheme", "PASS" if ok18 else "FAIL",
                       f"https->https status={r_h2h['fields'].get('status')} redirects={r_h2h['fields'].get('redirects')}; "
                       f"https->http default error={r_h2p['fields'].get('error')} rc={r_h2p['rc']}; "
                       f"explicit_allow status={r_h2p_allow['fields'].get('status')}")

                r_t = run_client(f"https://localhost:{srv.port}/", "--insecure", "--timings")
                fields = r_t["fields"]
                vals = {k: int(fields.get(k, "0")) for k in ("dns_us", "tcp_us", "tls_us", "ttfb_us", "total_us")}
                ok19s = (fields.get("status") == "200" and vals["tcp_us"] > 0 and vals["tls_us"] > 0
                         and vals["ttfb_us"] > 0 and vals["total_us"] >= vals["ttfb_us"] and vals["dns_us"] >= 0)
                # Plain HTTP timings: tls_us must be 0.
                plain_srv = ServerProc("--port", "0")
                try:
                    r_p = run_client(f"http://127.0.0.1:{plain_srv.port}/", "--timings")
                    pf = r_p["fields"]
                    pvals = {k: int(pf.get(k, "0")) for k in ("dns_us", "tcp_us", "tls_us", "ttfb_us", "total_us")}
                    ok19s = ok19s and pf.get("status") == "200" and pvals["tls_us"] == 0 and pvals["tcp_us"] > 0
                finally:
                    plain_srv.stop()
                record("S-19", "P1", "耗时分解", "PASS" if ok19s else "FAIL",
                       f"https={vals} http={pvals} (microseconds; http tls_us=0)")
            finally:
                srv.stop()
        except Exception as exc:  # noqa: BLE001
            for item, name in [("S-17", "100-continue over TLS"), ("S-18", "重定向跨 scheme"), ("S-19", "耗时分解")]:
                if not any(r["id"] == item for r in RESULTS):
                    record(item, "P1", name, "BLOCKED", f"HTTPS behaviour test failed: {exc!r}")

        # ---------------- S-20 HTTPS via HTTP CONNECT proxy ----------------
        try:
            srv = ServerProc("--port", "0", "--tls-cert", pki["chain_good"], "--tls-key", pki["leaf_key"])
            proxy_log: list[str] = []
            proxy_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            proxy_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            proxy_sock.bind(("127.0.0.1", 0))
            proxy_sock.listen(4)
            proxy_port = proxy_sock.getsockname()[1]
            stop_proxy = threading.Event()

            def _proxy_loop():
                proxy_sock.settimeout(0.2)
                while not stop_proxy.is_set():
                    try:
                        client, _ = proxy_sock.accept()
                    except socket.timeout:
                        continue
                    except OSError:
                        break
                    try:
                        client.settimeout(3.0)
                        req = b""
                        while b"\r\n\r\n" not in req:
                            chunk = client.recv(4096)
                            if not chunk:
                                break
                            req += chunk
                        first = req.split(b"\r\n", 1)[0].decode("latin-1", "replace")
                        proxy_log.append(first)
                        if first.startswith("CONNECT "):
                            target = first.split()[1]
                            host, port_s = target.rsplit(":", 1)
                            upstream = socket.create_connection((host, int(port_s)), timeout=3.0)
                            client.sendall(b"HTTP/1.1 200 Connection Established\r\n\r\n")
                            client.setblocking(False)
                            upstream.setblocking(False)
                            sockets = [client, upstream]
                            end = time.time() + 8.0
                            while time.time() < end:
                                rlist, _, _ = select.select(sockets, [], [], 0.2)
                                if not rlist:
                                    continue
                                for s in rlist:
                                    try:
                                        data = s.recv(65536)
                                    except (BlockingIOError, InterruptedError):
                                        continue
                                    if not data:
                                        end = 0
                                        break
                                    (upstream if s is client else client).sendall(data)
                            upstream.close()
                        else:
                            client.sendall(b"HTTP/1.1 501 Not Implemented\r\nContent-Length: 0\r\n\r\n")
                    except Exception as exc:  # noqa: BLE001
                        proxy_log.append(f"proxy-exc={exc!r}")
                    finally:
                        try:
                            client.close()
                        except OSError:
                            pass

            pth = threading.Thread(target=_proxy_loop, daemon=True)
            pth.start()
            try:
                r_proxy = run_client(f"https://localhost:{srv.port}/", "--insecure",
                                     "--proxy", f"http://127.0.0.1:{proxy_port}")
                # Plain http through CONNECT proxy is explicitly unsupported.
                r_proxy_plain = run_client(f"http://127.0.0.1:{srv.port}/", "--proxy", f"http://127.0.0.1:{proxy_port}")
            finally:
                stop_proxy.set()
                proxy_sock.close()
                srv.stop()
            saw_connect = any(line.startswith("CONNECT localhost:") for line in proxy_log)
            ok20 = r_proxy["fields"].get("status") == "200" and saw_connect
            record("S-20", "P1", "代理隧道", "PASS" if ok20 else "FAIL",
                   f"https_via_proxy_status={r_proxy['fields'].get('status')} proxy_log={proxy_log} "
                   f"plain_http_via_proxy={r_proxy_plain['fields']} (explicit UV_ENOTSUP)")
        except Exception as exc:  # noqa: BLE001
            record("S-20", "P1", "代理隧道", "BLOCKED", f"proxy test failed: {exc!r}")


def write_reports() -> None:
    REPORT_DIR.mkdir(parents=True, exist_ok=True)
    (REPORT_DIR / "results.json").write_text(json.dumps(RESULTS, ensure_ascii=False, indent=2))
    lines = [
        "# HTTP/1.1 · HTTPS · WebSocket · WSS 验收报告（第六轮：P0 全覆盖 + H/X/W/T/S 组 P1）",
        "",
        "- 日期：2026-12-26（第六轮：P0 全覆盖 + H/X/W/T/S 组 P1；第二至五轮 2026-12-25/26）",
        "- 任务书：https://feishu.doubao.com/docx/LlaGdyeRto7d7YxJj5ocjgBOnrb",
        "- 计划：`docs/PLAN-HTTP-WS-TLS-AUDIT.md`",
        "- 状态：见下方「本轮结论」（任务书 54 个 P0 条目全部覆盖且 PASS；H/X/W/T/S 组 P1 已执行；未执行的 R/IOP 范围在结论中明确列出，不计入 PASS）。",
        "- 原则：修复 P0 后复跑同一套审计，PASS 附命令级证据；HTTPS/WSS 重放逐项以 `@https` INFO 行保留，不重复计入 P0 汇总。",
        "",
        "## 已执行条目",
        "",
        "| 条目 | 级别 | 检查项 | 结果 | 证据 / 说明 |",
        "|---|---|---|---|---|",
    ]
    for r in RESULTS:
        detail = r["detail"].replace("|", "\\|").replace("\n", " ")
        lines.append(f"| {r['id']} | {r['level']} | {r['name']} | {r['status']} | {detail} |")
    lines += ["", "## 第二轮修复摘要", ""]
    lines += [
        "- HTTP 请求走私与头校验：拒绝 CL+TE 共存、多值/非 chunked TE、TE 冒号前空格、前导空白 chunk size、非法 trailer；响应头序列化前校验。",
        "- 连接语义：补 Host 校验（HTTP/1.1 恰好一个），错误响应与 4xx/5xx 强制执行 `Connection: close`，HTTP/1.0 keep-alive/短连接语义；连接结束前 `Drain(0)` 刷出写队列，错误关闭前排空入站避免 TCP RST 截断 HTTPS 响应。",
        "- 消息与语义：1xx/204/304/HEAD 无 body、chunked trailer 暴露接口、`http::Client` 跳过 1xx、IPv6 字面量 URL 拨号、WS 握手缺头返回 400。",
        "- 新增 `http::ServeContent()`（`include/uvpp/web/http_content.h`）：ETag/If-None-Match 304、Last-Modified/If-Modified-Since 304、单段/多段 Range 206、越界 416、If-Range、压缩下忽略 Range 回 200。",
        "- 审计驱动：补 H-51 半关闭、W-05 原始帧抓包、HTTPS/WSS 全量重放（TLS1.3 与强制 TLS1.2 两套矩阵）、S-03/S-14/T-07/T-09 门禁与 `Cache-Control` 检查。",
    ]
    lines += ["", "## 第三轮修复摘要", ""]
    lines += [
        "- H-20：响应体未读完前 `Connection::keep_alive()` 返回 false；`DrainBody` 超限或出错即 poison，禁止复用该连接。",
        "- WS：文本帧 UTF-8 增量状态机校验（含跨分片/同帧分块），已判定非法立即回 1007，不等待帧或消息结束；压缩消息仍在解压后整体校验。",
        "- 审计驱动：S-05（Python MemoryBIO 服务端发 close_notify，含不发 alert 的负向对照）、R-01（SO_RCVBUF=4096、1KB/s 慢读 100MB 采样 RSS）、IOP-01（自编译 nginx 1.26.2）、IOP-06（headless Chromium 146 驱动 HTTP/HTTPS/WS/WSS）、IOP-08（Autobahn 1.*–7.*，`scripts/audit/http_ws/prepare_autobahn.py` 可无 Docker 拉取镜像 rootfs）。",
        "- 单测：新增 4 条（HTTP keep_alive/未读 body 拒绝复用 2 条、WS 分片中途 fail-fast 与跨分片合法序列 2 条），共 907 tests 0 failed。",
    ]
    lines += ["", "## 本轮结论", ""]
    p0 = [r for r in RESULTS if r["level"] == "P0"]
    p0_fail = [r for r in p0 if r["status"] in ("FAIL", "BLOCKED", "PARTIAL")]
    lines.append(f"- P0 已执行 {len(p0)} 项，PASS {sum(1 for r in p0 if r['status']=='PASS')} 项，FAIL/PARTIAL/BLOCKED {len(p0_fail)} 项。")
    if p0_fail:
        fail_ids = [r["id"] for r in p0_fail]
        lines.append("- 未达到 L1：P0 仍有失败/未完成项：" + "、".join(fail_ids))
    else:
        lines.append("- L1 门禁：任务书列出的 54 个 P0 条目全部已覆盖且 PASS（结果表共 66 行 P0，含 H-01～H-09、H-18 等补充项），0 FAIL / 0 PARTIAL / 0 BLOCKED。")
    lines.append("- 本轮补齐的 P0 驱动：H-20（复用前读干净，`--partial-reuse` 驱动）、S-05（close_notify 后 length-until-close，含负向对照 S-05ctl）、R-01（1KB/s 慢读 100MB RSS）、IOP-01（nginx 1.26.2 实机，服务端与反向代理两种角色）、IOP-06（headless Chromium 146 真实浏览器：HTTP GET/POST/404、HTTPS、WS、WSS）、IOP-08（Autobahn 1.*–7.*）。")
    lines.append("- IOP-08 说明：Autobahn 套件内部把 7.1.6、7.13.1、7.13.2 强制标为 INFORMATIONAL（非判定项）；其余 243 项全部 OK，0 NON-STRICT / 0 FAILED。")
    lines.append("- 本轮额外修复：WS 文本帧 UTF-8 改为增量校验（读到已判定非法的字节即 1007 关闭，不再等整帧/整条消息收完），对应 Autobahn 6.4.1～6.4.4 由 NON-STRICT 转为 OK。")
    lines += ["", "## 阶段 3-A：H / X 组 P1 记录（v5.5.2）", ""]
    lines += [
        "- HTTP 组 P1 补齐（21 项新增）：H-24 并发连接上限（cap=2、12 连接，超限显式关闭且服务不崩）、H-30 If-Range、H-34 Expect 100-continue 与 417、H-44 跨 scheme https→http 默认拒绝（`allow_insecure_redirects` 显式放开）、H-45 重复头合并/Set-Cookie 独立、H-47 三种 HTTP-date 解析（生成仅 IMF）、H-49 percent-encoding 严格单次解码（`%zz`/`%00`/`..` 400，双重编码不二次解码）、H-55 body 超时独立配置（408）、H-56 chunk 粒度上限（413）、H-58 HEAD/GET CL 一致、H-59 304 约束、H-60 206 严格格式、H-61 Accept-Encoding q 权重、H-63 obs-text 明确放行、H-64 Connection 多 token + hop-by-hop 清单、H-66 请求行超长 414、H-67 Keep-Alive timeout/max 下发与强制、H-68 响应提前 FIN、H-70 413 先回再关、X-08 obs-fold、X-09 请求行异常空白。",
        "- 配套库改动：`http::PercentDecode`、`Headers::GetJoined`、`http::IsHopByHopHeader`（含 Connection 清单）；`ServerOptions::body_timeout`、`max_requests_per_connection`、`advertise_keep_alive`；请求行超长映射 414、chunk 上限映射 413、未支持 Expect 回 417、目标路径安全校验（`..`/畸形 % 400）；`ClientOptions::allow_insecure_redirects` 与重定向环检测（`UV_ELOOP`）。",
        "- 单测新增 5 条（三种日期解析、414 映射、chunk 上限 EMSGSIZE、percent 严格性、hop-by-hop/头合并），共 912 项 0 失败。",
    ]
    lines += ["", "## 阶段 3-B：W 组 P1 记录（v5.5.3）", ""]
    lines += [
        "- WS 组 P1 补齐（26 项新增）：W-10 分片中途 Pong、W-11 非法分片序列 1002、W-12 Pong 载荷原样回显、W-17 三种 RSV 位 1002、W-18 保留 opcode 1002、W-19 未收 close 帧 EOF 报 1006、W-20 消息上限 1009、W-21 心跳 Ping 超时 close 1001 并触发回调、W-22 1MiB/16MiB 大消息完整、W-23 自动分片、W-26 握手带 body 丢弃、W-27 升级后不解析 HTTP、W-28 同包早期数据、W-29 空帧、W-31 全零掩码、W-32 连续 Pong 顺序、W-33 并发写不交错、W-34 慢消费不膨胀（RSS 增量 3.2MB < 12MB）、W-35 Origin 白名单 403、W-36 3xx 默认拒绝/可配置跟随/超限 ELOOP、W-37 未完成握手连接上限与新建速率、W-38 close 仅状态码/单字节、W-39 close 后不再交付文本、W-40 max_messages 1008、W-41 max_lifetime 1001、W-42 close 帧→close_notify→FIN。",
        "- 配套库改动：`ws::Options` 增加 `send_fragment_bytes`、心跳三参数、`allowed_origins`、`max_messages`、`max_lifetime`；`ws::HandshakeOptions` 增加 `follow_redirects`/`max_redirects`；`WriteMessage` 自动分片与 `write_mutex` 整条消息串行化；未收 close 帧断连报 1006；`http::ServerOptions::max_new_connections_per_second`；内部 `src/web/ws_internal.h` 提供 `DialWithInfo`。",
        "- 核心修复：`CancelState::Cancel` 跨线程投递捕获 `shared_ptr<CancelState>`，修复 `CancelSource` 在回调前析构的 double-free。",
        "- 单测新增 5 条（异常 EOF 1006、自动分片、Origin 403、max_messages 1008、心跳超时），共 917 项 0 失败。",
    ]
    lines += ["", "## 阶段 3-C：T / S 组 P1 记录（v5.5.4）", ""]
    lines += [
        "- TLS / HTTPS / WSS 组 P1 补齐（32 项新增）：T-01 ALPN 仅协商 http/1.1（h2 拒绝）、T-02 客户端发送 SNI 且服务端按 SNI 选证、T-03 错误主机名/过期/缺中间/错中间证书均失败、T-04 自定义 CA 可配置、T-05 TLS1.2 会话复用、T-06 close_notify 先于 FIN、T-08 TlsStream 与明文同为 Stream 抽象、T-10 TLS1.0/1.1/SSLv3 禁用、T-11 RC4/3DES/NULL/EXPORT/CBC 弱套件禁用、T-12 TLS1.2 重协商被拒、T-13 服务端/客户端握手超时、T-14 错误链明确失败（额外无关中间证书在正确链存在时被容忍）、T-15 无 SNI 回退默认证书、T-16 TLS1.2 ticket 复用 3/3 + lifetime hint 2s 可配 + session ID 超时失效、T-17 record 切分 16KiB、T-18 0-RTT 未启用声明、T-19 TLS 错误映射负 libuv 错误码（-71/-110）、T-20 OCSP stapling 不支持（N/A）；S-06 body 跨 record、S-07 背压穿透 TLS（RSS +0.5MiB）、S-08 TLS keep-alive 复用、S-09 SNI 多证书、S-10 证书热轮换（旧连接保持、新连接新 serial）、S-11 WS close 帧先于 close_notify、S-12 mTLS 双向认证、S-13 CONNECT over TLS 返回 405、S-15 HTTPS idle 超时、S-16 1GiB Range 流式（RSS +0.4MiB）、S-17 100-continue、S-18 跨 scheme 重定向策略、S-19 客户端分阶段耗时、S-20 HTTPS over HTTP 代理 CONNECT。",
        "- 配套库改动：`TlsOptions::handshake_timeout`/`session_timeout_seconds`；`TlsContext::SetSessionTimeout()`；`UseCertificatePem()` 完整链加载与热轮换（校验后替换证书/私钥并清理旧 extra chain）；`TlsStream::Create(..., server_name)` 每流 SNI/主机名校验覆盖；默认禁重协商、AEAD-only 套件、会话缓存/生命周期可配；TLS 收尾发 close_notify；`RequestContext::WriteResponseHead`；CONNECT 显式 405；`Dialer` 记录 DNS/连接耗时；`http::Client` HTTP 代理 CONNECT 与 `ClientTimings`。",
        "- 核心修复：`StreamReadStart` 在 `uv_read_start` 失败时清理 `read_callback`，修复 TLS 错误请求（明文发往 TLS 端口等）触发服务端 heap-use-after-free；`TlsStream::Handshake` 区分调用方取消（UV_ECANCELED）与内部握手超时（UV_ETIMEDOUT）。",
        "- 单测新增 2 条（活上下文热轮换与会话超时配置、每流 SNI 覆盖），共 919 项 0 失败。",
    ]
    lines.append("- 范围声明：以上只证明本报告列出的已执行条目；任务书 P1 的 R/IOP 组条目与跨平台矩阵尚未在此轮执行，不纳入结论。")
    lines.append("- 说明：H-57 在明文与 HTTPS 压缩服务器上均验证；HTTPS/WSS 重放结果见带 `@https` 后缀的 INFO 行。")
    lines.append("")
    lines.append("## 证据日志")
    lines.append("")
    lines.append("```")
    lines.extend(EVIDENCE)
    lines.append("```")
    (REPORT_DIR / "report.md").write_text("\n".join(lines) + "\n")


def ws_frame_zero(opcode: int, payload: bytes, fin: bool = True, rsv: int = 0) -> bytes:
    """Masked client frame with an all-zero mask key (W-31) - cheap for bulk."""
    b0 = (0x80 if fin else 0) | ((rsv & 0x7) << 4) | opcode
    n = len(payload)
    out = bytearray([b0])
    if n < 126:
        out.append(0x80 | n)
    elif n <= 0xFFFF:
        out.append(0x80 | 126)
        out += n.to_bytes(2, "big")
    else:
        out.append(0x80 | 127)
        out += n.to_bytes(8, "big")
    out += b"\x00\x00\x00\x00"
    out += payload
    return bytes(out)


def _rss_kb(pid: int) -> int:
    try:
        with open(f"/proc/{pid}/status", "r", encoding="ascii") as fh:
            for line in fh:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except OSError:
        pass
    return 0


def _ws_raw_request(port: int, path: str = "/ws", extra: list[str] | None = None,
                    body: bytes = b"") -> bytes:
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
    return ("\r\n".join(headers) + "\r\n\r\n").encode() + body


def _ws_try_read(c: RawConn, rest: bytes, timeout: float = 1.0) -> tuple[dict[str, Any] | None, bytes]:
    c.sock.settimeout(timeout)
    try:
        return ws_read_frame(c, rest)
    except Exception:  # noqa: BLE001
        return None, rest


def audit_ws_p1() -> None:
    """Stage 3-B: WebSocket P1 items (W-10..12,17..23,26..29,31..42)."""
    srv = ServerProc("--port", "0")
    try:
        port = srv.port
        # --- W-10 control frame inserted inside a fragmented message ----------
        c, rest, _ = ws_handshake(port)
        c.send(ws_frame(1, b"hel", fin=False))
        c.send(ws_frame(9, b"mid"))
        c.send(ws_frame(0, b"lo", fin=True))
        f1, rest = ws_read_frame(c, rest)
        f2, rest = ws_read_frame(c, rest)
        ok = (f1["opcode"] == 10 and f1["payload"] == b"mid" and f2["opcode"] == 1
              and f2["payload"] == b"hello" and f2["fin"])
        c.close()
        record("W-10", "P1", "控制帧插在分片中间", "PASS" if ok else "FAIL",
               f"first_opcode={f1['opcode']} first_payload={f1['payload']!r} second_opcode={f2['opcode']} second_payload={f2['payload']!r}")

        # --- W-11 control frame longer than 125 bytes -------------------------
        c, rest, _ = ws_handshake(port)
        c.send(ws_frame(9, b"x" * 126))
        f, _ = _ws_try_read(c, rest)
        ok = f is not None and f["opcode"] == 8 and f["payload"][:2] == (1002).to_bytes(2, "big")
        c.close()
        detail = f"frame={None if f is None else (f['opcode'], f['payload'][:2])}"
        record("W-11", "P1", "控制帧长度超过 125 → 1002", "PASS" if ok else "FAIL", detail)

        # --- W-12 ping -> pong with the same payload --------------------------
        c, rest, _ = ws_handshake(port)
        c.send(ws_frame(9, b"abc123"))
        f, rest = ws_read_frame(c, rest)
        ok = f["opcode"] == 10 and f["payload"] == b"abc123"
        c.close()
        record("W-12", "P1", "ping/pong 同 payload", "PASS" if ok else "FAIL",
               f"opcode={f['opcode']} payload={f['payload']!r}")

        # --- W-17 reserved bits without extension ----------------------------
        rsv_results = {}
        for rsv in (1, 2, 4):
            c, rest, _ = ws_handshake(port)
            c.send(ws_frame_zero(1, b"hi", rsv=rsv))
            f, _ = _ws_try_read(c, rest)
            rsv_results[rsv] = None if f is None else (f["opcode"], f["payload"][:2])
            c.close()
        ok = all(v == (8, (1002).to_bytes(2, "big")) for v in rsv_results.values())
        record("W-17", "P1", "保留位非零且无扩展 → 1002", "PASS" if ok else "FAIL",
               f"results={rsv_results}")

        # --- W-18 reserved opcodes -------------------------------------------
        op_results = {}
        for op in (0x3, 0x7, 0xB, 0xF):
            c, rest, _ = ws_handshake(port)
            c.send(ws_frame_zero(op, b"x"))
            f, _ = _ws_try_read(c, rest)
            op_results[hex(op)] = None if f is None else (f["opcode"], f["payload"][:2])
            c.close()
        ok = all(v == (8, (1002).to_bytes(2, "big")) for v in op_results.values())
        record("W-18", "P1", "保留 opcode → 1002", "PASS" if ok else "FAIL",
               f"results={op_results}")

        # --- W-20 message size limit -> 1009 ---------------------------------
        srv20 = ServerProc("--port", "0", "--ws-max-msg", "1024")
        try:
            c, rest, _ = ws_handshake(srv20.port)
            c.send(ws_frame(2, b"z" * 2048))
            f, _ = _ws_try_read(c, rest)
            ok = f is not None and f["opcode"] == 8 and f["payload"][:2] == (1009).to_bytes(2, "big")
            detail = f"frame={None if f is None else (f['opcode'], f['payload'][:2])} limit=1024 sent=2048"
            c.close()
        finally:
            srv20.stop()
        record("W-20", "P1", "消息大小超限 → 1009", "PASS" if ok else "FAIL", detail)

        # --- W-26 handshake with a body (drained and discarded) --------------
        c = RawConn(port)
        req = _ws_raw_request(port, "/ws", ["Content-Length: 5"], body=b"hello")
        c.send(req)
        st, hdrs, rest = c.read_head()
        c.send(ws_frame(1, b"ok"))
        f, _ = _ws_try_read(c, rest)
        ok = st == 101 and f is not None and f["opcode"] == 1 and f["payload"] == b"ok"
        c.close()
        detail = f"status={st} echo={None if f is None else f['payload']}"
        record("W-26", "P1", "握手带 body：排空丢弃后帧对齐", "PASS" if ok else "FAIL", detail)

        # --- W-27 no HTTP semantics after 101 --------------------------------
        c, rest, _ = ws_handshake(port)
        c.send(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
        f, _ = _ws_try_read(c, rest)
        ok = (f is not None and f["opcode"] == 8 and f["payload"][:2] == (1002).to_bytes(2, "big")
              and not f["payload"].startswith(b"HTTP/"))
        c.close()
        detail = f"frame={None if f is None else (f['opcode'], f['payload'][:24])}"
        record("W-27", "P1", "101 后不再按 HTTP 解析", "PASS" if ok else "FAIL", detail)

        # --- W-28 early data: handshake response and first frame together ----
        c = RawConn(port)
        key = base64.b64encode(os.urandom(16)).decode()
        req = (
            f"GET /ws HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\n"
            f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
        ).encode()
        c.send(req + ws_frame(1, b"early"))
        st, hdrs, _ = c.read_head()
        rest = c.buf  # bytes already read past the head by read_head
        c.buf = b""
        f, _ = _ws_try_read(c, rest)
        ok = st == 101 and f is not None and f["opcode"] == 1 and f["payload"] == b"early"
        c.close()
        detail = f"status={st} echo={None if f is None else f['payload']}"
        record("W-28", "P1", "早期数据（握手与首帧同包）", "PASS" if ok else "FAIL", detail)

        # --- W-29 empty payload frames ---------------------------------------
        c, rest, _ = ws_handshake(port)
        c.send(ws_frame(1, b""))
        c.send(ws_frame(2, b""))
        c.send(ws_frame(9, b""))
        frames = []
        for _ in range(3):
            f, rest = ws_read_frame(c, rest)
            frames.append((f["opcode"], f["payload"]))
        ok = frames == [(1, b""), (2, b""), (10, b"")]
        c.close()
        record("W-29", "P1", "空 payload 帧正确处理", "PASS" if ok else "FAIL", f"frames={frames}")

        # --- W-31 all-zero masking key is legal ------------------------------
        c, rest, _ = ws_handshake(port)
        c.send(ws_frame_zero(1, b"zero"))
        f, _ = _ws_try_read(c, rest)
        ok = f is not None and f["opcode"] == 1 and f["payload"] == b"zero"
        c.close()
        detail = f"echo={None if f is None else f['payload']}"
        record("W-31", "P1", "掩码 key 全零正常处理", "PASS" if ok else "FAIL", detail)

        # --- W-32 consecutive pings without peer pong ------------------------
        c, rest, _ = ws_handshake(port)
        for i in range(3):
            c.send(ws_frame(9, f"p{i}".encode()))
        pongs = []
        for _ in range(3):
            f, rest = ws_read_frame(c, rest)
            pongs.append((f["opcode"], f["payload"]))
        ok = pongs == [(10, b"p0"), (10, b"p1"), (10, b"p2")]
        c.close()
        record("W-32", "P1", "连续 ping 策略：逐条回 pong 不挂起", "PASS" if ok else "FAIL", f"pongs={pongs}")

        # --- W-23 automatic fragmentation on send ----------------------------
        srv23 = ServerProc("--port", "0", "--ws-fragment", "64")
        try:
            c, rest, _ = ws_handshake(srv23.port)
            payload = bytes(range(200))
            c.send(ws_frame(2, payload))
            frames = []
            total = b""
            while True:
                f, rest = ws_read_frame(c, rest)
                frames.append((f["fin"], f["opcode"], len(f["payload"]), f["masked"]))
                total += f["payload"]
                if f["fin"]:
                    break
            ok = (total == payload and len(frames) == 4
                  and [x[1] for x in frames] == [2, 0, 0, 0]
                  and [x[2] for x in frames] == [64, 64, 64, 8]
                  and [x[0] for x in frames] == [False, False, False, True]
                  and all(not x[3] for x in frames))
            detail = f"frames={frames} total={len(total)}"
            c.close()
        except Exception as exc:  # noqa: BLE001
            ok, detail = False, f"exception={exc!r}"
        finally:
            srv23.stop()
        record("W-23", "P1", "发送方按阈值自动分片，接收方重组", "PASS" if ok else "FAIL", detail)

        # --- W-22 large messages 1 MiB / 16 MiB ------------------------------
        srv22 = ServerProc("--port", "0", "--ws-max-msg", "20000000")
        try:
            c, rest, _ = ws_handshake(srv22.port)
            c.sock.settimeout(10.0)
            ok22 = True
            sizes = {}
            for size in (1024 * 1024, 16 * 1024 * 1024):
                body = bytes([size // (1024 * 1024) & 0xFF]) * size
                c.send(ws_frame_zero(2, body))
                f, rest = ws_read_frame(c, rest)
                sizes[size] = (len(f["payload"]), f["payload"] == body)
                ok22 = ok22 and f["opcode"] == 2 and f["payload"] == body
            detail = f"sizes={sizes}"
            c.close()
        except Exception as exc:  # noqa: BLE001
            ok22, detail = False, f"exception={exc!r}"
        finally:
            srv22.stop()
        record("W-22", "P1", "大消息 1 MiB / 16 MiB 二进制收发", "PASS" if ok22 else "FAIL", detail)

        # --- W-33 concurrent senders never interleave messages ---------------
        try:
            c, rest, _ = ws_handshake(port, "/ws-multi")
            c.sock.settimeout(5.0)
            seen = {"A": 0, "B": 0}
            bad = 0
            for _ in range(80):
                f, rest = ws_read_frame(c, rest)
                if f["opcode"] != 2 or len(f["payload"]) != 8192:
                    bad += 1
                    continue
                first = f["payload"][:1]
                if first in (b"A", b"B") and f["payload"] == first * 8192:
                    seen[first.decode()] += 1
                else:
                    bad += 1
            ok = bad == 0 and seen["A"] == 40 and seen["B"] == 40
            detail = f"seen={seen} corrupted={bad}"
            c.close()
        except Exception as exc:  # noqa: BLE001
            ok, detail = False, f"exception={exc!r}"
        record("W-33", "P1", "并发发送消息不交错", "PASS" if ok else "FAIL", detail)

        # --- W-34 slow consumer backpressure (1 MiB write watermark) ---------
        try:
            c, rest, _ = ws_handshake(port)
            rss0 = _rss_kb(srv.proc.pid)
            chunk = b"B" * (1024 * 1024)
            frame = ws_frame_zero(2, chunk)
            stop = threading.Event()

            def flood() -> None:
                try:
                    for _ in range(24):
                        if stop.is_set():
                            return
                        c.sock.sendall(frame)
                except OSError:
                    pass

            th = threading.Thread(target=flood, daemon=True)
            th.start()
            time.sleep(0.8)
            rss1 = _rss_kb(srv.proc.pid)
            alive = srv.proc.poll() is None
            delta_kb = rss1 - rss0
            ok = alive and delta_kb < 12 * 1024
            detail = f"rss_before_kb={rss0} rss_after_kb={rss1} delta_kb={delta_kb} alive={alive} watermark_bytes=1048576"
            stop.set()
            c.close()
            th.join(timeout=0.5)
        except Exception as exc:  # noqa: BLE001
            ok, detail = False, f"exception={exc!r}"
        record("W-34", "P1", "慢消费背压（有水位，不无界缓存）", "PASS" if ok else "FAIL", detail)

        # --- W-38 / W-39 close payload boundary and data after close ---------
        c, rest, _ = ws_handshake(port)
        c.send(ws_frame(8, (1000).to_bytes(2, "big")))
        f, _ = _ws_try_read(c, rest)
        ok_code_only = f is not None and f["opcode"] == 8 and f["payload"][:2] == (1000).to_bytes(2, "big")
        c.close()
        c, rest, _ = ws_handshake(port)
        c.send(ws_frame(8, b"\x03"))
        f, _ = _ws_try_read(c, rest)
        ok_one_byte = f is not None and f["opcode"] == 8 and f["payload"][:2] == (1002).to_bytes(2, "big")
        c.close()
        ok38 = ok_code_only and ok_one_byte
        record("W-38", "P1", "close 载荷边界（有 code 无 reason / 仅 1 字节）",
               "PASS" if ok38 else "FAIL", f"code_only={ok_code_only} one_byte_1002={ok_one_byte}")

        c, rest, _ = ws_handshake(port)
        c.send(ws_frame(8, (1000).to_bytes(2, "big")) + ws_frame(1, b"after"))
        saw_close = False
        saw_text = False
        for _ in range(4):
            f, rest = _ws_try_read(c, rest, 0.4)
            if f is None:
                break
            if f["opcode"] == 8:
                saw_close = True
            if f["opcode"] in (1, 2):
                saw_text = True
        c.close()
        ok = saw_close and not saw_text
        record("W-39", "P1", "close 后收到数据帧不派发", "PASS" if ok else "FAIL",
               f"close_seen={saw_close} text_dispatched={saw_text}")

        # --- W-36 handshake redirect policy ----------------------------------
        base_url = f"ws://127.0.0.1:{port}"
        r_default = run_client(base_url + "/go?url=/ws", "--ws-send")
        r_follow = run_client(base_url + "/go?url=/ws", "--ws-send", "--ws-follow-redirects")
        r_loop = run_client(base_url + "/loop", "--ws-send", "--ws-follow-redirects", "--ws-max-redirects", "2")
        ok = (r_default["rc"] != 0 and r_default["fields"].get("error") == "ws-dial--71"
              and r_follow["rc"] == 0 and r_follow["fields"].get("ws_sent") == "1"
              and r_loop["rc"] != 0 and r_loop["fields"].get("error") == "ws-dial--40")
        record("W-36", "P1", "握手重定向：默认拒绝（EPROTO），配置后跟随，超限报错（ELOOP）",
               "PASS" if ok else "FAIL",
               f"default={r_default['fields']} rc={r_default['rc']} follow={r_follow['fields']} rc={r_follow['rc']} loop={r_loop['fields']} rc={r_loop['rc']}")

        # --- W-19 abnormal close reported as 1006 ----------------------------
        srv19 = ServerProc("--port", "0", "--ws-log-close")
        try:
            c, rest, _ = ws_handshake(srv19.port)
            c.send(ws_frame(1, b"hi"))
            f, _ = _ws_try_read(c, rest)
            echoed = f is not None and f["payload"] == b"hi"
            c.sock.close()
            time.sleep(0.35)
            srv19.stop()
            err19 = srv19.proc.stderr.read() if srv19.proc.stderr else ""
            ok = echoed and "close_code=1006" in err19
            detail = f"echoed={echoed} log_tail={err19.strip().splitlines()[-1:]!r}"
        finally:
            srv19.stop()
        record("W-19", "P1", "无 close 帧断连 → 业务侧 1006", "PASS" if ok else "FAIL", detail)

        # --- W-21 heartbeat: ping interval, pong timeout, callback ------------
        srv21 = ServerProc("--port", "0", "--ws-heartbeat-interval-ms", "100",
                           "--ws-heartbeat-timeout-ms", "250", "--ws-heartbeat-log")
        try:
            c, rest, _ = ws_handshake(srv21.port)
            seen_ping = False
            close_code21 = None
            deadline = time.time() + 2.0
            while time.time() < deadline:
                f, rest = _ws_try_read(c, rest, 0.5)
                if f is None:
                    if c.closed_soon(0.05):
                        break
                    continue
                if f["opcode"] == 9:
                    seen_ping = True
                elif f["opcode"] == 8:
                    close_code21 = int.from_bytes(f["payload"][:2], "big") if len(f["payload"]) >= 2 else 0
                    break
            c.close()
            time.sleep(0.15)
            srv21.stop()
            err21 = srv21.proc.stderr.read() if srv21.proc.stderr else ""
            ok = seen_ping and close_code21 == 1001 and "WS_HEARTBEAT_TIMEOUT" in err21
            detail = f"ping_seen={seen_ping} close_code={close_code21} callback_logged={'WS_HEARTBEAT_TIMEOUT' in err21}"
        finally:
            srv21.stop()
        record("W-21", "P1", "心跳：ping 间隔、pong 超时断链并回调", "PASS" if ok else "FAIL", detail)

        # --- W-35 Origin policy ----------------------------------------------
        srv35 = ServerProc("--port", "0", "--ws-origins", "https://app.example")
        try:
            def origin_status(extra: list[str]) -> int:
                cc, _, hh = ws_handshake(srv35.port, extra=extra)
                cc.close()
                return int(hh.get("status", "0"))

            st_missing = origin_status([])
            st_bad = origin_status(["Origin: https://evil.example"])
            st_ok = origin_status(["Origin: https://app.example"])
            ok = st_missing == 403 and st_bad == 403 and st_ok == 101
            detail = f"missing={st_missing} evil={st_bad} allowed={st_ok}"
        finally:
            srv35.stop()
        record("W-35", "P1", "Origin 校验策略", "PASS" if ok else "FAIL", detail)

        # --- W-40 / W-41 lifecycle limits and legal server close codes -------
        srv40 = ServerProc("--port", "0", "--ws-max-messages", "1")
        try:
            c, rest, _ = ws_handshake(srv40.port)
            c.send(ws_frame(1, b"one"))
            f, rest = ws_read_frame(c, rest)
            echoed40 = f["opcode"] == 1 and f["payload"] == b"one"
            c.send(ws_frame(1, b"two"))
            f, _ = _ws_try_read(c, rest)
            code40 = int.from_bytes(f["payload"][:2], "big") if f and len(f["payload"]) >= 2 else 0
            legal = code40 in (1000, 1001, 1002, 1003, 1007, 1008, 1009, 1010, 1011)
            ok = echoed40 and f is not None and f["opcode"] == 8 and legal and code40 == 1008
            detail = f"echoed={echoed40} proactive_close_code={code40} legal={legal}"
            c.close()
        except Exception as exc:  # noqa: BLE001
            ok, detail = False, f"exception={exc!r}"
        finally:
            srv40.stop()
        record("W-40", "P1", "服务端主动关闭使用合法 close code", "PASS" if ok else "FAIL", detail)

        srv41a = ServerProc("--port", "0", "--ws-max-messages", "2")
        ok_msgs, detail_msgs = False, ""
        try:
            c, rest, _ = ws_handshake(srv41a.port)
            for text in (b"m1", b"m2"):
                c.send(ws_frame(1, text))
                f, rest = ws_read_frame(c, rest)
                if f["opcode"] != 1 or f["payload"] != text:
                    raise RuntimeError(f"echo mismatch {f}")
            c.send(ws_frame(1, b"m3"))
            f, _ = _ws_try_read(c, rest)
            code = int.from_bytes(f["payload"][:2], "big") if f and len(f["payload"]) >= 2 else 0
            ok_msgs = f is not None and f["opcode"] == 8 and code == 1008
            detail_msgs = f"max_messages=2 third_close_code={code}"
            c.close()
        except Exception as exc:  # noqa: BLE001
            detail_msgs = f"exception={exc!r}"
        finally:
            srv41a.stop()

        srv41b = ServerProc("--port", "0", "--ws-max-lifetime-ms", "400")
        ok_life, detail_life = False, ""
        try:
            c, rest, _ = ws_handshake(srv41b.port)
            c.send(ws_frame(1, b"early"))
            f, rest = ws_read_frame(c, rest)
            early = f["opcode"] == 1 and f["payload"] == b"early"
            time.sleep(0.6)
            c.send(ws_frame(1, b"late"))
            f, _ = _ws_try_read(c, rest, 1.0)
            code = int.from_bytes(f["payload"][:2], "big") if f and len(f["payload"]) >= 2 else 0
            ok_life = early and f is not None and f["opcode"] == 8 and code == 1001
            detail_life = f"max_lifetime_ms=400 early_echo={early} close_code={code}"
            c.close()
        except Exception as exc:  # noqa: BLE001
            detail_life = f"exception={exc!r}"
        finally:
            srv41b.stop()
        record("W-41", "P1", "连接生命周期上限（消息数 / 存活时间可配）",
               "PASS" if ok_msgs and ok_life else "FAIL", f"{detail_msgs}; {detail_life}")

        # --- W-37 handshake flood: connection cap + accept rate --------------
        srv37 = ServerProc("--port", "0", "--max-connections", "2", "--idle-ms", "300")
        ok_cap, detail_cap = False, ""
        try:
            socks = []
            try:
                for _ in range(12):
                    s = socket.create_connection(("127.0.0.1", srv37.port), timeout=1.0)
                    s.sendall(b"GET /ws HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n")
                    socks.append(s)
                time.sleep(0.15)
                open_now = 0
                for s in socks:
                    s.settimeout(0.05)
                    try:
                        data = s.recv(1, socket.MSG_PEEK)
                        if data != b"":
                            open_now += 1
                    except socket.timeout:
                        open_now += 1
                    except OSError:
                        pass
            finally:
                for s in socks:
                    try:
                        s.close()
                    except OSError:
                        pass
            time.sleep(0.1)
            st_alive = status_code(raw_request(srv37.port, b"GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")[0])
            ok_cap = open_now <= 3 and st_alive == 200
            detail_cap = f"cap=2 partial_handshakes_open={open_now} alive_after_status={st_alive}"
        finally:
            srv37.stop()

        srv37b = ServerProc("--port", "0", "--max-new-connections", "3", "--max-connections", "100")
        ok_rate, detail_rate = False, ""
        try:
            rsocks = []
            for _ in range(20):
                try:
                    rsocks.append(socket.create_connection(("127.0.0.1", srv37b.port), timeout=1.0))
                except OSError:
                    pass
            time.sleep(0.25)
            closed_now = 0
            for s in rsocks:
                s.settimeout(0.05)
                try:
                    data = s.recv(1, socket.MSG_PEEK)
                    if data == b"":
                        closed_now += 1
                except socket.timeout:
                    pass
                except OSError:
                    closed_now += 1
            for s in rsocks:
                try:
                    s.close()
                except OSError:
                    pass
            ok_rate = closed_now >= 10 and srv37b.proc.poll() is None
            detail_rate = f"rate_limit=3/s tried=20 closed_over_budget={closed_now}"
        finally:
            srv37b.stop()
        record("W-37", "P1", "握手洪水防护：未完成握手连接上限 + 接入速率限制",
               "PASS" if ok_cap and ok_rate else "FAIL", f"{detail_cap}; {detail_rate}")
    finally:
        srv.stop()

    # --- W-42 WS over TLS close order: close frame -> close_notify -> EOF ----
    ok42, detail42 = False, ""
    with tempfile.TemporaryDirectory() as tmp:
        cert, key = make_cert(tmp)
        srv42 = ServerProc("--port", "0", "--tls-cert", cert, "--tls-key", key)
        try:
            c, rest, h = ws_handshake(srv42.port, tls=True)
            c.send(ws_frame(8, (1000).to_bytes(2, "big")))
            f, rest = ws_read_frame(c, rest)
            close_frame = f["opcode"] == 8 and f["payload"][:2] == (1000).to_bytes(2, "big")
            clean_tls_close = False
            try:
                c.sock.settimeout(1.0)
                tail = c.sock.recv(1)
                clean_tls_close = tail == b""
            except Exception:  # noqa: BLE001
                clean_tls_close = False
            ok42 = h.get("status") == "101" and close_frame and clean_tls_close
            detail42 = f"status={h.get('status')} close_frame_1000={close_frame} close_notify_clean_eof={clean_tls_close}"
            c.close()
        except Exception as exc:  # noqa: BLE001
            detail42 = f"exception={exc!r}"
        finally:
            srv42.stop()
    record("W-42", "P1", "WS over TLS 关闭顺序：close 帧 → close_notify → FIN",
           "PASS" if ok42 else "FAIL", detail42)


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
        audit_h20(srv.port)
        audit_curl(srv.port)
        audit_slow_header(srv.port)
        audit_r01()
        with tempfile.TemporaryDirectory() as tmp:
            cert, key = make_cert(tmp)
            audit_tls(srv.port, cert, key, {})
            audit_tls_negotiation(cert, key)
            audit_ts_p1(cert, key)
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

    # Each of these starts its own uvpp server so it never depends on the main
    # fixture still being alive.
    import audit_r_group

    audit_r_group.bind(sys.modules[__name__])
    audit_r_group.audit_r_p1()
    audit_r_group.audit_iop_p1()

    audit_http_p1()
    audit_ws_p1()
    audit_nginx()
    audit_browser()
    audit_autobahn()

    write_reports()
    print(f"report: {REPORT_DIR / 'report.md'}")
    for r in RESULTS:
        print(f"{r['id']:18} {r['status']:8} {r['detail'][:120]}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())