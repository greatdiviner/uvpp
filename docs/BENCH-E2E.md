# Eight-scenario end-to-end benchmark

What this measures, how to reproduce it, and what the numbers are allowed to mean.
The headline table lives in [README.md](../README.md); this page is the method behind it.

## Matrix

Two axes, four scenarios per workload family:

| | no compression | compression |
|---|---|---|
| **HTTP** | `http` | `http gzip` |
| **HTTPS** | `https` | `https gzip` |
| **WS** | `ws` | `ws + permessage-deflate` |
| **WSS** | `wss` | `wss + permessage-deflate` |

Competitor per family: **nginx 1.18** for HTTP/HTTPS, **uWebSockets** for WS/WSS.
Each is the fastest widely used implementation in its family, which is why the
comparison is worth anything.

Workloads:

- HTTP/HTTPS: 1 KiB body, keep-alive, 16 connections x 20 000 requests.
- WS/WSS: 4 KiB text echo, 16 connections x 8-deep pipeline x 20 000 messages.
- Compression is off by default in uvpp (BREACH); the compressed cells enable it
  explicitly on both sides.
- CPU per request = server-side `user + sys` from `/proc/<pid>/stat`, divided by
  the request count. Client runs pinned to another core.

## Running it

```sh
sh scripts/bench-regression.sh          # all eight
sh scripts/bench-regression.sh http     # four HTTP cells
sh scripts/bench-regression.sh ws       # four WS cells
```

Prerequisites (paths overridable by environment):

- `uvpp_bench_io_path` built with TLS + zlib-ng: `/home/user/build-uvpp/`
- a `uws_echo` build: `/home/user/uws/uws_echo`
- nginx test configs whose `root` is on **tmpfs** (`/dev/shm/www`)
- TLS material: `cert.pem` / `key.pem`
- the WS client (`wsc_nz`) and, for error bars, `pairbench.sh`

## Three traps that invalidate results

1. **Timers on this class of host.** `rdtsc`, `clock_gettime(MONOTONIC)` and
   `uv_hrtime()` all cost ~4 µs per call here (AMD EPYC under a hypervisor, no
   vDSO fast path). Any per-read or per-write timing built on them is noise.
   Use whole-process CPU accounting instead.
2. **nginx `root` on overlayfs.** `open` + `sendfile` then cost ~1 ms per
   request: 79 000 qps collapses to 1 400. Keep the docroot on `/dev/shm`.
3. **Absolute cost drifts by more than 2x within a day.** The same binary,
   same competitor, same machine measured `user 4.03 us / 94.9k qps` in the
   morning and `6.50 us / 81.6k qps` in the afternoon. Only a ratio between
   the two implementations measured *alternately in the same window* means
   anything.

Because of (3), a single-cell verdict needs pairing: `pairbench.sh` runs uvpp
and the competitor alternately N rounds, reports the median paired difference
with MAD, and refuses to decide when MAD exceeds 0.05 µs (user) / 0.06 µs (CPU).

## Baseline to regress against

Recorded on the reference host, judged as ratios (uvpp / competitor) and as CPU
per request; the absolute microseconds are deliberately omitted because they do
not survive a day on that host.

| Scenario | QPS ratio | CPU ratio (uvpp / competitor) |
|---|---|---|
| HTTP | 149% | 0.64x |
| HTTP gzip | 134% | 0.81x |
| HTTPS | 124% | 0.78x |
| HTTPS gzip | 122% | 0.81x |
| WS | 99-102% | 1.09x |
| WS deflate | 212% | 0.45x |
| WSS | 106-108% | 1.08x |
| WSS deflate | 202% | 0.47x |

`sys` is lower than the competitor in all eight cells; what remains is user-space.
The WS/WSS plaintext cells are the two not yet ahead on CPU, and the paired
measurement puts the gap at +0.16 µs per message at 64 B and +0.19 µs at 4 KiB —
a fixed per-message cost, not payload work.

## What has already been ruled out for those ~0.16 µs

Each of these was measured, not argued:

| Hypothesis | Verdict | Evidence |
|---|---|---|
| Send-side payload copy (uWS uses `writev` with 2 iovecs) | no | gap is +0.160 us at 64 B vs +0.190 at 4 KiB; 4 KiB of copying would be worth 0.15-0.2 us, so 64 B would drop near zero |
| One malloc per message | no | 20 000 echoes -> 1 067 mallocs total (0.053/msg) |
| Extra syscalls | no | 0.54 vs 0.52 per message; `epoll_ctl` MOD is 0 for uvpp; both batch ~5 messages per read/write |
| Oversized awaiters | no | `ReadViewOp` 96 B + `WriteOp` 80 B = a few dozen cycles, not 416 |

The residual is pure user-space instruction and memory traffic. Splitting it
further needs a sampling profiler (`perf`) on a frequency-locked host; the
reference host has neither, which is why micro-optimisation stopped there.

## Multi-worker scaling (SO_REUSEPORT)

`http::Server` / `ws` scale the same way nginx's `reuseport` and uWebSockets'
exclusive port do: N loops, N servers, one endpoint, the kernel hashing
connections across them.

```cpp
auto pool = LoopPool::Create({.workers = N}, &rc);   // one loop per thread
pool->Start();
for (std::size_t i = 0; i < N; ++i) {                // one server per worker
  http::ServerOptions options;
  options.reuse_port = true;                         // SO_REUSEPORT bind
  co_await http::Server::Listen(pool->At(i), endpoint, options);
}
```

Nothing crosses a loop boundary: each worker owns its sockets, connections and
metrics, which is the only shape a `uv_loop_t` can be scaled in.

What this host cannot show: with `nproc = 2` a 2-worker server leaves one core for
the client, so the measured slope is flat by construction, not by defect. A
4-core-or-more box is required to judge scaling efficiency; the acceptance test
is QPS ~= N x single-worker with CPU per request unchanged and the two workers'
accept counts within a few percent of 50/50.

Verified here: both workers bind one endpoint with `reuse_port = 1`, 20 000
4 KiB echoes go through with `errors = 0`, and one worker serves the same
~134-153k qps as the single-loop benchmark binary - the pool adds nothing to the
per-connection path.

## Repeating the WS comparison from scratch

```sh
sh /home/user/pairbench.sh ws 0 0 5    # ws plaintext, 5 pairs
sh /home/user/pairbench.sh ws 1 0 5    # wss plaintext
sh /home/user/pairbench.sh ws 0 1 5    # ws deflate
sh /home/user/pairbench.sh ws 1 1 5    # wss deflate
```

Output shape:

```
pairs=5
qps      uvpp=162,900 comp=158,975 ratio=102.1% (MAD 0.4)
user Δ   +0.190 us (MAD 0.000)
cpu  Δ   +0.130 us (MAD 0.000)
verdict  可判定
```

`verdict 可判定` means the noise floor is low enough to act on; anything else is
a request for more rounds or a cleaner window, not a result.
