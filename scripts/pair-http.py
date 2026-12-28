#!/usr/bin/env python3
"""One HTTP cell as alternating pairs, the way the WS cells are measured.

scripts/pair-http.py <uvpp|nginx> <gz 0|1> <tls 0|1> [pairs] [conns] [reqs] [body]

Paths come from the environment (UVPP_BIN, UVPP_NGINX, UVPP_CERT, UVPP_KEY,
UVPP_LOGS, UVPP_DOCROOT) so the same script works on any host.

Server pinned to core 0, client to core 1, same window, alternating A/B/A/B.
Server CPU comes from per-thread schedstat (nanoseconds), split into user and
system, so a pair reports qps and us/request for both sides and the verdict
("judgeable") when the pair-difference is above the pair-to-pair MAD.

Ports: uvpp 26610+, nginx 21610+ (so a stale listener on one side can never
serve the other side's run).
"""
import json
import os
import re
import statistics
import subprocess
import sys
import time

BIN = os.environ.get("UVPP_BIN", "build/uvpp_bench_io_path")
NGINX = os.environ.get("UVPP_NGINX", "/usr/sbin/nginx")
CERT = os.environ.get("UVPP_CERT", "certs/cert.pem")
KEY = os.environ.get("UVPP_KEY", "certs/key.pem")
LOGS = os.environ.get("UVPP_LOGS", "/tmp")
DOCROOT = os.environ.get("UVPP_DOCROOT", "/dev/shm/www")
# The ruler matters as much as the server: the in-tree client's `--close` path
# makes the *server* look 2x (see docs/BENCH-E2E.md, "One request per
# connection"). Setting UVPP_CLIENT_REF swaps in benchmarks/http/connclose.c -
# a 40-line connect/write/read-to-EOF/close client - for the one-request-per-
# connection cell, and refuses to run the TLS/gzip cells it cannot speak.
CLIENT_REF = os.environ.get("UVPP_CLIENT_REF", "")
SHORT_CLIENT = os.environ.get("UVPP_SHORT_CLIENT", "/tmp/uvpp-bench-short/connclose")
REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def build_short_client():
    """Compiles the reference one-request-per-connection client on demand."""
    src = os.path.join(REPO, "benchmarks", "http", "connclose.c")
    if not os.path.exists(src):
        raise RuntimeError(f"missing reference client source: {src}")
    if os.path.exists(SHORT_CLIENT) and os.path.getmtime(SHORT_CLIENT) >= os.path.getmtime(src):
        return SHORT_CLIENT
    os.makedirs(os.path.dirname(SHORT_CLIENT), exist_ok=True)
    cc = os.environ.get("CC", "cc")
    subprocess.run([cc, "-O2", "-o", SHORT_CLIENT, src], check=True)
    return SHORT_CLIENT


def threads_cpu(pid_list):
    """(user_ns, sys_ns) summed over every thread of every pid, from schedstat.

    schedstat field 1 is the on-CPU time in nanoseconds; it does not split user
    and system, so the user/sys split comes from /proc/<pid>/stat plus a
    per-thread inclusion check of the pid's task list.
    """
    total = 0
    for pid in pid_list:
        base = f"/proc/{pid}/task"
        try:
            tids = os.listdir(base)
        except OSError:
            continue
        for tid in tids:
            try:
                with open(f"{base}/{tid}/schedstat") as f:
                    total += int(f.read().split()[0])
            except OSError:
                pass
    return total


def user_sys_jiffies(pid_list):
    user = 0
    system = 0
    for pid in pid_list:
        try:
            with open(f"/proc/{pid}/stat") as f:
                data = f.read()
        except OSError:
            continue
        rest = data[data.rindex(")") + 2:].split()
        user += int(rest[11])
        system += int(rest[12])
    return user, system


def descendants(pid):
    out = [pid]
    try:
        kids = subprocess.run(["pgrep", "-P", str(pid)], capture_output=True,
                              text=True).stdout.split()
    except Exception:
        kids = []
    for kid in kids:
        out.extend(descendants(int(kid)))
    return out


NGINX_CONF = """worker_processes 1;
error_log {logs}/nginx_pair_err.log warn;
pid {logs}/nginx_pair.pid;
worker_rlimit_nofile 65535;
events {{ worker_connections 4096; }}
http {{
  access_log off;
  sendfile on;
  tcp_nopush on;
  tcp_nodelay on;
  keepalive_requests 1000000;
  keepalive_timeout 300;
  server_tokens off;
  gzip {gz};
  gzip_min_length 1;
  gzip_comp_level 6;
  gzip_types text/plain;
  gzip_vary on;
  server {{
    listen {port} {ssl}backlog=512;
{ssl_lines}    location / {{ root {docroot}; }}
  }}
}}
"""


def start_nginx(port, gz, tls):
    conf = f"/tmp/nginx_pair_{port}.conf"
    ssl_lines = ""
    ssl = ""
    if tls:
        ssl = "ssl "
        ssl_lines = (f"    ssl_certificate {CERT};\n"
                     f"    ssl_certificate_key {KEY};\n"
                     "    ssl_protocols TLSv1.2 TLSv1.3;\n")
    with open(conf, "w") as f:
        f.write(NGINX_CONF.format(logs=LOGS, docroot=DOCROOT, gz="on" if gz else "off",
                              port=port, ssl=ssl, ssl_lines=ssl_lines))
    if os.path.exists(f"{LOGS}/nginx_pair.pid"):
        try:
            with open(f"{LOGS}/nginx_pair.pid") as f:
                subprocess.run(["kill", "-9", f.read().strip()], stderr=subprocess.DEVNULL)
        except OSError:
            pass
        try:
            os.remove(f"{LOGS}/nginx_pair.pid")
        except OSError:
            pass
    time.sleep(0.3)
    subprocess.run(["taskset", "-c", "0", NGINX, "-c", conf], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(0.9)
    with open(f"{LOGS}/nginx_pair.pid") as f:
        master = int(f.read().strip())
    return master, descendants(master)


def stop_nginx(master):
    subprocess.run(["kill", "-QUIT", str(master)], stderr=subprocess.DEVNULL)
    time.sleep(0.4)


def run_once(impl, gz, tls, conns, reqs, body, port):
    total = conns * reqs
    subprocess.run(["pkill", "-9", "-x", "uvpp_bench_io_p"], stderr=subprocess.DEVNULL)
    srv = None
    master = None
    if impl == "uvpp":
        args = ["taskset", "-c", "0", BIN, "--mode", "server", "--port", str(port),
                "--body", str(body), "--idle-timeout-ms", "0"]
        if gz:
            args.append("--gzip")
        if tls:
            args += ["--tls", CERT, KEY]
        log = open("/tmp/httppair_srv.log", "w")
        srv = subprocess.Popen(args, stdout=log, stderr=subprocess.STDOUT)
        time.sleep(1.3)
        pids = [srv.pid]
    else:
        master, pids = start_nginx(port, gz, tls)

    ensure_docroot(body)
    if not sanity_ok(port, tls, body):
        raise RuntimeError(f"{impl}: / does not serve a {body}-byte 200 (missing docroot?)")

    s0 = threads_cpu(pids)
    u0, y0 = user_sys_jiffies(pids)
    c0 = os.times()
    cenv = dict(os.environ)
    if CLIENT_REF:
        if gz or tls:
            raise RuntimeError("the reference client speaks plain HTTP only: drop gz/tls")
        cargs = ["taskset", "-c", "1", build_short_client(), str(port),
                 str(conns), str(reqs)]
    else:
        cargs = ["taskset", "-c", "1", BIN, "--mode", "client", "--port", str(port),
                 "--conns", str(conns), "--requests", str(reqs), "--body", "64",
                 "--no-latency"]
        if gz:
            cargs.append("--gzip")
        if tls:
            cargs.append("--https")
        if os.environ.get("UVPP_CLOSE"):
            # one request per connection: the cell measures accept + teardown
            cargs.append("--close")
    cli = subprocess.run(cargs, capture_output=True, text=True, env=cenv)
    c1 = os.times()
    s1 = threads_cpu(pids)
    u1, y1 = user_sys_jiffies(pids)

    if srv is not None:
        srv.kill()
        srv.wait()
    else:
        stop_nginx(master)

    text = cli.stdout + cli.stderr
    m = re.search(r"qps=([0-9.]+)", text)
    if not m:
        raise RuntimeError(text[-400:])
    qps = float(m.group(1))
    cpu_us = (s1 - s0) / 1e9 / total * 1e6
    du = (u1 - u0) / os.sysconf("SC_CLK_TCK") * 1e6 / total
    ds = (y1 - y0) / os.sysconf("SC_CLK_TCK") * 1e6 / total
    cli_us = ((c1.children_user - c0.children_user) +
              (c1.children_system - c0.children_system)) / total * 1e6
    return {"qps": qps, "cpu": cpu_us, "user": du, "sys": ds, "cli": cli_us}


def ensure_docroot(body):
    """Put a |body|-byte file where nginx expects it, matching what uvpp serves.

    Deliberately unconditional: /dev/shm is tmpfs, so a reboot or a cleanup pass
    empties it, and an nginx with no document root answers 404 - which the client
    happily counts as a completed request.
    """
    os.makedirs(DOCROOT, exist_ok=True)
    path = os.path.join(DOCROOT, "index.html")
    want = b"x" * body
    try:
        if open(path, "rb").read() == want:
            return
    except OSError:
        pass
    with open(path, "wb") as f:
        f.write(want)


def sanity_ok(port, tls, body):
    """One request must come back 200, and decode to exactly |body| bytes.

    This exists because a missing nginx docroot once made every nginx response a
    404 that the client still counted as a completed request - the whole window
    looked valid, and the gzip cells silently compared compressed against
    uncompressed.  curl's %{size_download} is the wire size, so the body is
    decoded here instead of trusted from curl.
    """
    cmd = ["curl", "-s", "-D", "/tmp/httppair_hdr.txt"]
    if tls:
        cmd.append("-k")
    cmd += ["-o", "/tmp/httppair_body.bin", f"http{'s' if tls else ''}://127.0.0.1:{port}/"]
    subprocess.run(cmd, capture_output=True, text=True)
    with open("/tmp/httppair_hdr.txt", errors="replace") as f:
        head = f.read().lower()
    if " 200 " not in head.split("\n")[0] + " ":
        return False
    raw = open("/tmp/httppair_body.bin", "rb").read()
    if "content-encoding: gzip" in head:
        import gzip as _gz
        try:
            raw = _gz.decompress(raw)
        except Exception:
            return False
    return len(raw) == body


def main():
    impl = sys.argv[1]
    gz = int(sys.argv[2])
    tls = int(sys.argv[3])
    pairs = int(sys.argv[4]) if len(sys.argv) > 4 else 5
    conns = int(sys.argv[5]) if len(sys.argv) > 5 else 16
    reqs = int(sys.argv[6]) if len(sys.argv) > 6 else 20000
    body = int(sys.argv[7]) if len(sys.argv) > 7 else 1024
    other = "nginx" if impl == "uvpp" else "uvpp"
    ports = {"uvpp": 26610, "nginx": 21610}

    rows = []
    for i in range(pairs):
        got = {}
        for who in (impl, other):
            got[who] = run_once(who, gz, tls, conns, reqs, body,
                                ports[who] + (i % 2))
            print("  ", i, who, json.dumps({k: round(v, 2) for k, v in got[who].items()}),
                  flush=True)
        rows.append((got[impl], got[other]))

    def med(idx, key):
        return statistics.median([r[idx][key] for r in rows])

    qa, qb = med(0, "qps"), med(1, "qps")
    dang = [r[0]["qps"] - r[1]["qps"] for r in rows]
    mad = statistics.median([abs(d - statistics.median(dang)) for d in dang])
    print(json.dumps({
        "impl": impl, "gz": gz, "tls": tls, "pairs": pairs,
        "qps_a": int(qa), "qps_b": int(qb), "ratio": round(qa / qb * 100, 1),
        "qps_mad": round(mad, 1),
        "ra_cpu": round(med(0, "cpu"), 3), "rb_cpu": round(med(1, "cpu"), 3),
        "cpu_ratio": round(med(0, "cpu") / med(1, "cpu"), 2),
        "ra_user": round(med(0, "user"), 3), "rb_user": round(med(1, "user"), 3),
        "ra_sys": round(med(0, "sys"), 3), "rb_sys": round(med(1, "sys"), 3),
        "ra_cli": round(med(0, "cli"), 2), "rb_cli": round(med(1, "cli"), 2),
        "verdict": "judgeable" if abs(statistics.median(dang)) > 3 * mad else "within noise",
    }))


if __name__ == "__main__":
    main()
