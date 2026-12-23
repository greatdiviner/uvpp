#!/usr/bin/env python3
"""tquic plaintext bulk cells (pacing off): retry on stall, record stall counts."""
import json
import os
import subprocess
import time

import run_bench as rb

RESULTS = os.path.join(rb.ROOT, "results.jsonl")
MAX_ATTEMPTS = 2
ATTEMPT_TIMEOUT = 22


def load_done():
    done = set()
    for line in open(RESULTS):
        r = json.loads(line)
        if "error" in r.get("res", {}):
            continue
        done.add((r["workload"], r["stack"], r["mode"], r["scenario"], r["rep"]))
    return done


def main():
    rb.kill_stragglers()
    done = load_done()
    todo = [(s, r) for s, _ in rb.BULK_SCENARIOS for r in range(rb.BULK_REPS)
            if ("bulk", "tquic", "plain", s, r) not in done]
    if not todo:
        print("nothing to do")
        return
    srv = rb.start_server("tquic", True, rb.BULK_SIZE, rb.SPORTS["tquic"])
    try:
        with open(RESULTS, "a") as out:
            for scen_name, scen in rb.BULK_SCENARIOS:
                reps = [r for s, r in todo if s == scen_name]
                for rep in reps:
                    stalls = 0
                    res = None
                    for attempt in range(MAX_ATTEMPTS):
                        seed = abs(hash("tqplain_%s_%d_%d" % (scen_name, rep, attempt))) % (2 ** 31) + 1
                        proxy = rb.start_proxy(scen, rb.LPORTS["tquic"], rb.SPORTS["tquic"], seed,
                                               "bulk_tquic_plain_%s_r%d_a%d" % (scen_name, rep, attempt))
                        t0 = time.time()
                        try:
                            res = rb.run_bulk("tquic", True, rb.LPORTS["tquic"], rb.BULK_SIZE,
                                              timeout=ATTEMPT_TIMEOUT)
                        except subprocess.TimeoutExpired:
                            res = None
                            stalls += 1
                        elapsed = time.time() - t0
                        psum = rb.stop_proxy(proxy)
                        if res is not None and "error" not in res:
                            break
                        time.sleep(0.3)
                    rec = {"workload": "bulk", "stack": "tquic", "mode": "plain", "variant": "nopacing",
                           "scenario": scen_name, "rep": rep, "elapsed": round(elapsed, 3),
                           "attempts": stalls + (1 if (res and "error" not in res) else 0),
                           "stalls": stalls, "proxy": psum,
                           "res": res if res is not None else {"error": "stall_timeout"}}
                    out.write(json.dumps(rec) + "\n")
                    out.flush()
                    rb.log("tqplain %s r%d stalls=%d -> %s" % (scen_name, rep, stalls,
                           json.dumps({k: res.get(k) for k in ("xfer_ms", "mbps")}) if res and "error" not in res else "STALL"))
                    time.sleep(0.3)
    finally:
        rb.stop_server(srv)
    rb.kill_stragglers()
    rb.log("tqplain done")


if __name__ == "__main__":
    main()