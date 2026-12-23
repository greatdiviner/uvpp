#!/usr/bin/env python3
"""uvpp QUIC stack evaluation harness: msquic vs xquic vs tquic, encrypted & plaintext.

Every client and server pair talks through the userspace UDP impairment proxy
(udpip), so all three stacks see identical delay / jitter / loss / bandwidth
conditions on the same host.  Results are appended to results.jsonl (resume-safe).
"""
import json
import os
import re
import signal
import subprocess
import sys
import time

ROOT = "/home/user/vm/quic-eval"
XQUIC = "/home/user/vm/xquic/build/tests"
TQUIC = "/home/user/vm/tquic/target/release"
RESULTS = os.path.join(ROOT, "results.jsonl")

BULK_SIZE = 4 * 1024 * 1024
SMALL_SIZE = 16
SEQ_COUNT = 100

BULK_SCENARIOS = [
    ("clean", {}),
    ("rtt20", {"delay": 10}),
    ("rtt50", {"delay": 25}),
    ("rtt100", {"delay": 50}),
    ("rtt50_l1", {"delay": 25, "loss": 0.01}),
    ("rtt50_l3", {"delay": 25, "loss": 0.03}),
    ("bw20_rtt40", {"delay": 20, "bw": 20, "queue": 128}),
    ("bw20_rtt40_l2", {"delay": 20, "bw": 20, "queue": 128, "loss": 0.02}),
    ("jit_rtt20", {"delay": 10, "jitter": 5}),
]
SEQ_SCENARIOS = [
    ("clean", {}),
    ("rtt20", {"delay": 10}),
    ("rtt50", {"delay": 25}),
    ("rtt50_l1", {"delay": 25, "loss": 0.01}),
    ("rtt100", {"delay": 50}),
]
BULK_REPS = 3
SEQ_REPS = 1

SPORTS = {"msquic": 14501, "xquic": 14502, "tquic": 14503}
LPORTS = {"msquic": 14601, "xquic": 14602, "tquic": 14603}
SEQ_LPORTS = {"msquic": 14701, "xquic": 14702, "tquic": 14703}


def tq_env():
    e = dict(os.environ)
    e["TQ_NO_PACING"] = "1"
    return e


def log(msg):
    print("[%s] %s" % (time.strftime("%H:%M:%S"), msg), flush=True)


def kill_stragglers():
    for name in ("bench_msq", "test_server", "tquic_server", "udpip", "test_client", "tquic_client"):
        subprocess.run(["pkill", "-x", name], stderr=subprocess.DEVNULL, stdout=subprocess.DEVNULL)


def proxy_args(scen):
    a = []
    if "delay" in scen:
        a += ["--delay-ms", str(scen["delay"])]
    if "jitter" in scen:
        a += ["--jitter-ms", str(scen["jitter"])]
    if "loss" in scen:
        a += ["--loss", str(scen["loss"])]
    if "bw" in scen:
        a += ["--bw-mbps", str(scen["bw"])]
    if "queue" in scen:
        a += ["--queue", str(scen["queue"])]
    return a


def start_proxy(scen, lport, sport, seed, label):
    cmd = [os.path.join(ROOT, "udpip"), str(lport), str(sport)] + proxy_args(scen) + [
        "--seed", str(seed), "--label", label]
    p = subprocess.Popen(cmd, stderr=subprocess.PIPE, stdout=subprocess.DEVNULL, cwd=ROOT, text=True)
    time.sleep(0.25)
    return p


def stop_proxy(p):
    summary = {}
    try:
        p.send_signal(signal.SIGINT)
        _, err = p.communicate(timeout=5)
        m = re.search(r"SUMMARY (.*)", err or "")
        if m:
            for kv in m.group(1).split():
                k, _, v = kv.partition("=")
                if k != "label":
                    summary[k] = int(v)
    except Exception:
        p.kill()
    return summary


def start_server(stack, plain, size, sport):
    if stack == "msquic":
        cmd = [os.path.join(ROOT, "bench_msq"), "server", str(sport),
               os.path.join(ROOT, "cert.pem"), os.path.join(ROOT, "key.pem"), str(size)]
        if plain:
            cmd.append("--plaintext")
        p = subprocess.Popen(cmd, cwd=ROOT, stdout=subprocess.DEVNULL,
                             stderr=open(os.path.join(ROOT, "srv_%s_%d.log" % (stack, sport)), "w"))
        time.sleep(0.6)
        return p
    if stack == "xquic":
        cmd = [os.path.join(XQUIC, "test_server"), "-a", "127.0.0.1", "-p", str(sport),
               "-c", "c", "-l", "e", "-s", str(size)]
        p = subprocess.Popen(cmd, cwd=os.path.join(ROOT, "xqrun"),
                             stdout=open(os.path.join(ROOT, "srv_%s_%d.log" % (stack, sport)), "w"),
                             stderr=subprocess.STDOUT)
        time.sleep(0.9)
        return p
    if stack == "tquic":
        cmd = [os.path.join(TQUIC, "tquic_server"), "-l", "127.0.0.1:%d" % sport,
               "--cert", os.path.join(ROOT, "cert.pem"), "--key", os.path.join(ROOT, "key.pem"),
               "--root", os.path.join(ROOT, "tqroot"), "--congestion-control-algor", "CUBIC"]
        if plain:
            cmd.append("--disable-encryption")
        p = subprocess.Popen(cmd, cwd=ROOT, env=tq_env(),
                             stdout=open(os.path.join(ROOT, "srv_%s_%d.log" % (stack, sport)), "w"),
                             stderr=subprocess.STDOUT)
        time.sleep(1.0)
        return p
    raise ValueError(stack)


def stop_server(p):
    try:
        p.terminate()
        p.wait(timeout=3)
    except Exception:
        try:
            p.kill()
        except Exception:
            pass
    time.sleep(0.25)


def kv_parse(line):
    out = {}
    for k, v in re.findall(r"(\w+)=([^\s/]+)", line):
        try:
            out[k] = float(v)
        except ValueError:
            out[k] = v
    return out


def parse_kv_ext(line):
    """kv_parse that tolerates slash-separated values (keep as string)."""
    out = {}
    for m in re.finditer(r"(\w+)=([^\s]+)", line):
        k, v = m.group(1), m.group(2)
        try:
            out[k] = float(v)
        except ValueError:
            out[k] = v
    return out


def percentile(sorted_vals, p):
    if not sorted_vals:
        return None
    k = (len(sorted_vals) - 1) * p / 100.0
    lo = int(k)
    hi = min(lo + 1, len(sorted_vals) - 1)
    return sorted_vals[lo] + (sorted_vals[hi] - sorted_vals[lo]) * (k - lo)


def run_bulk(stack, plain, lport, size, timeout=100):
    if stack == "msquic":
        cmd = [os.path.join(ROOT, "bench_msq"), "client", "download", "127.0.0.1", str(lport), str(size)]
        if plain:
            cmd.append("--plaintext")
        r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)
        line = next((l for l in r.stdout.splitlines() if l.startswith("RESULT")), None)
        if line is None:
            return {"error": "no RESULT", "rc": r.returncode, "out": r.stdout[-300:], "err": r.stderr[-300:]}
        d = parse_kv_ext(line)
        return {
            "xfer_ms": d.get("xfer_ms"), "total_ms": d.get("total_ms"), "hs_ms": d.get("hs_ms"),
            "mbps": d.get("mbps"), "rtt_us": d.get("rtt_us"), "suspected_lost": d.get("suspected_lost"),
            "spurious_lost": d.get("spurious_lost"), "send_pkts": d.get("send_pkts"),
            "recv_pkts": d.get("recv_pkts"), "cwin": d.get("cwin"), "mtu": d.get("mtu"),
            "plaintext_neg": d.get("plaintext"), "bytes": d.get("bytes"),
        }
    if stack == "xquic":
        cmd = [os.path.join(XQUIC, "test_client"), "-a", "127.0.0.1", "-p", str(lport),
               "-G", "-n", "1", "-P", "1", "-t", "1", "-c", "c", "-l", "e"]
        if plain:
            cmd.append("-N")
        r = subprocess.run(cmd, cwd=os.path.join(ROOT, "xqrun"), capture_output=True, text=True, timeout=timeout)
        out = r.stdout
        m = re.search(r"\[rr_benchmark\]\|request_time:(\d+)\|request_size:(\d+)\|response_size:(\d+)\|", out)
        if not m:
            return {"error": "no rr_benchmark", "rc": r.returncode, "out": out[-300:], "err": r.stderr[-300:]}
        req_us, resp = int(m.group(1)), int(m.group(3))
        stats = re.findall(r"send_count:(\d+), lost_count:(\d+), tlp_count:(\d+), recv_count:(\d+), srtt:(\d+)", out)
        retx = re.findall(r"retx:(\d+), sent:(\d+)", out)
        d = {
            "xfer_ms": req_us / 1000.0, "mbps": resp * 8.0 / req_us, "bytes": resp,
            "retx": max((int(x[0]) for x in retx), default=None),
            "sent": max((int(x[1]) for x in retx), default=None),
        }
        if stats:
            s = stats[-1]
            d.update({"sent_pkts": int(s[0]), "lost_pkts": int(s[1]), "tlp": int(s[2]),
                      "recv_pkts": int(s[3]), "srtt_us": int(s[4])})
        return d
    if stack == "tquic":
        cmd = [os.path.join(TQUIC, "tquic_client"), "--connect-to", "127.0.0.1:%d" % lport,
               "https://localhost:%d/big.bin" % lport, "--total-requests-per-thread", "1",
               "--max-requests-per-conn", "1", "--congestion-control-algor", "CUBIC"]
        if plain:
            cmd.append("--disable-encryption")
        r = subprocess.run(cmd, cwd=ROOT, env=tq_env(), capture_output=True, text=True, timeout=timeout)
        out = r.stdout
        mfin = re.search(r"finished in ([0-9.]+)(ms|s)", out)
        mreq = re.search(r"min: ([0-9.]+), max: ([0-9.]+), mean: ([0-9.]+)", out)
        mpk = re.search(r"recv pkts: (\d+), sent pkts: (\d+), lost pkts: (\d+)", out)
        mok = re.search(r"requests: sent (\d+), finish (\d+), success (\d+)", out)
        if not (mreq and mok and mok.group(3) == "1"):
            return {"error": "tquic request failed", "rc": r.returncode, "out": out[-400:], "err": r.stderr[-300:]}
        req_us = float(mreq.group(3))
        total_ms = float(mfin.group(1)) * (1 if mfin.group(2) == "ms" else 1000)
        d = {"xfer_ms": req_us / 1000.0, "total_ms": total_ms, "mbps": size * 8.0 / req_us, "bytes": size}
        if mpk:
            d.update({"recv_pkts": int(mpk.group(1)), "sent_pkts": int(mpk.group(2)), "lost_pkts": int(mpk.group(3))})
        return d
    raise ValueError(stack)


def run_seq(stack, plain, lport, n, size, timeout=240):
    """n sequential request/response exchanges (response = size bytes) on one connection."""
    if stack == "msquic":
        cmd = [os.path.join(ROOT, "bench_msq"), "client", "seq", "127.0.0.1", str(lport), str(n), str(size)]
        if plain:
            cmd.append("--plaintext")
        r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)
        line = next((l for l in r.stdout.splitlines() if l.startswith("RESULT")), None)
        if line is None:
            return {"error": "no RESULT", "rc": r.returncode, "out": r.stdout[-300:], "err": r.stderr[-300:]}
        d = parse_kv_ext(line)
        m = re.search(r"lat_us\(min/avg/p50/p95/p99/max\)=" + r"([0-9.]+)/" * 5 + r"([0-9.]+)", line)
        res = {"count": n, "hs_ms": d.get("hs_ms"), "total_ms": d.get("total_ms")}
        if m:
            parts = [float(x) / 1000.0 for x in m.groups()]
            res.update({"min_ms": parts[0], "avg_ms": parts[1], "p50_ms": parts[2],
                        "p95_ms": parts[3], "p99_ms": parts[4], "max_ms": parts[5]})
        return res
    if stack == "xquic":
        cmd = [os.path.join(XQUIC, "test_client"), "-a", "127.0.0.1", "-p", str(lport),
               "-G", "-n", str(n), "-P", "1", "-t", "2", "-c", "c", "-l", "e"]
        if plain:
            cmd.append("-N")
        r = subprocess.run(cmd, cwd=os.path.join(ROOT, "xqrun"), capture_output=True, text=True, timeout=timeout)
        vals = [int(m) / 1000.0 for m in re.findall(r"\[rr_benchmark\]\|request_time:(\d+)\|", r.stdout)]
        if len(vals) < n:
            return {"error": "short xquic seq", "got": len(vals), "rc": r.returncode, "out": r.stdout[-300:]}
        vals = vals[:n]
        sv = sorted(vals)
        return {"count": len(vals), "min_ms": sv[0], "avg_ms": sum(vals) / len(vals),
                "p50_ms": percentile(sv, 50), "p95_ms": percentile(sv, 95), "p99_ms": percentile(sv, 99),
                "max_ms": sv[-1]}
    if stack == "tquic":
        cmd = [os.path.join(TQUIC, "tquic_client"), "--connect-to", "127.0.0.1:%d" % lport,
               "https://localhost:%d/small.bin" % lport, "--total-requests-per-thread", str(n),
               "--max-requests-per-conn", "0", "--max-concurrent-requests", "1",
               "--congestion-control-algor", "CUBIC"]
        if plain:
            cmd.append("--disable-encryption")
        r = subprocess.run(cmd, cwd=ROOT, env=tq_env(), capture_output=True, text=True, timeout=timeout)
        out = r.stdout
        mmin = re.search(r"min: ([0-9.]+), max: ([0-9.]+), mean: ([0-9.]+)", out)
        mmed = re.search(r"median: ([0-9.]+), p80: ([0-9.]+), p90: ([0-9.]+), p99: ([0-9.]+)", out)
        mok = re.search(r"requests: sent (\d+), finish (\d+), success (\d+)", out)
        if not (mmin and mmed and mok and int(mok.group(3)) >= n):
            return {"error": "tquic seq failed", "rc": r.returncode, "out": out[-400:], "err": r.stderr[-300:]}
        return {"count": n, "min_ms": float(mmin.group(1)) / 1000.0, "max_ms": float(mmin.group(2)) / 1000.0,
                "avg_ms": float(mmin.group(3)) / 1000.0, "p50_ms": float(mmed.group(1)) / 1000.0,
                "p90_ms": float(mmed.group(3)) / 1000.0, "p99_ms": float(mmed.group(4)) / 1000.0}
    raise ValueError(stack)


def load_done():
    done = set()
    if os.path.exists(RESULTS):
        with open(RESULTS) as f:
            for line in f:
                try:
                    r = json.loads(line)
                    if isinstance(r.get("res"), dict) and "error" in r["res"]:
                        continue
                    done.add((r["workload"], r["stack"], r["mode"], r["scenario"], r["rep"]))
                except Exception:
                    pass
    return done


def main():
    kill_stragglers()
    done = load_done()
    only = sys.argv[1] if len(sys.argv) > 1 else None  # optional filter: bulk|seq|stack name
    with open(RESULTS, "a") as out:
        for workload, scenarios, reps in (("bulk", BULK_SCENARIOS, BULK_REPS), ("seq", SEQ_SCENARIOS, SEQ_REPS)):
            if only and only not in (workload, "all") and only not in ("msquic", "xquic", "tquic"):
                continue
            for stack in ("msquic", "xquic", "tquic"):
                if only in ("msquic", "xquic", "tquic") and only != stack:
                    continue
                for mode in ("enc", "plain"):
                    if stack == "tquic" and mode == "plain" and workload == "bulk":
                        continue  # handled by run_tq_plain.py (stall-prone, retried there)
                    plain = mode == "plain"
                    size = BULK_SIZE if workload == "bulk" else SMALL_SIZE
                    sport = SPORTS[stack]
                    # skip whole group if already complete
                    need = [s for s, _ in scenarios for r in range(reps)
                            if (workload, stack, mode, s, r) not in done]
                    if not need:
                        continue
                    srv = start_server(stack, plain, size, sport)
                    lports = LPORTS if workload == "bulk" else SEQ_LPORTS
                    try:
                        for scen_name, scen in scenarios:
                            for rep in range(reps):
                                key = (workload, stack, mode, scen_name, rep)
                                if key in done:
                                    continue
                                label = "%s_%s_%s_%s_r%d" % (workload, stack, mode, scen_name, rep)
                                seed = abs(hash(label)) % (2 ** 31) + 1
                                lport = lports[stack]
                                proxy = start_proxy(scen, lport, sport, seed, label)
                                t0 = time.time()
                                try:
                                    if workload == "bulk":
                                        res = run_bulk(stack, plain, lport, size)
                                    else:
                                        res = run_seq(stack, plain, lport, SEQ_COUNT, size)
                                except subprocess.TimeoutExpired:
                                    res = {"error": "timeout"}
                                except Exception as e:  # noqa
                                    res = {"error": repr(e)}
                                elapsed = time.time() - t0
                                psum = stop_proxy(proxy)
                                variant = "nopacing" if stack == "tquic" else "default"
                                rec = {"workload": workload, "stack": stack, "mode": mode, "variant": variant,
                                       "scenario": scen_name, "rep": rep, "elapsed": round(elapsed, 3),
                                       "proxy": psum, "res": res}
                                out.write(json.dumps(rec) + "\n")
                                out.flush()
                                log("%s %s %s %s r%d: %s" % (workload, stack, mode, scen_name, rep,
                                    json.dumps({k: res.get(k) for k in ("xfer_ms", "mbps", "p50_ms", "avg_ms", "error") if k in res})))
                                time.sleep(0.25)
                    finally:
                        stop_server(srv)
    log("done")


if __name__ == "__main__":
    main()