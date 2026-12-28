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
- the batched WS client (`benchmarks/ws/wsc.c`, built with zlib-ng, see below) and, for error bars, `pairbench.sh`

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
| HTTP | 158% | 0.60x |
| HTTP gzip | 131% | 0.79x |
| HTTPS | 129% | 0.75x |
| HTTPS gzip | 121% | 0.81x |
| WS | 105% | 1.05x |
| WS deflate | 243% | 0.39x |
| WSS | 109% | 1.10x |
| WSS deflate | 226% | 0.43x |

All eight rows are the 2026-12-28 window: the WS/WSS rows with the batched WS
client (see "The WS client was the ceiling" below), the HTTP rows with the HTTP
pair harness (see "Judging the HTTP four cells" below). Only ratios inside one
window mean anything; the previous HTTP baseline (149% / 134% / 124% / 122%)
came from a window that could not be reproduced side by side, and one pass of
the HTTP harness measured nginx against a missing document root (see that
section) - the numbers above are the first window with the guard in place.

`sys` is lower than the competitor in all eight cells; what remains is user-space.
The WS/WSS plaintext cells are the two not ahead on CPU: level on QPS (105% and
109%), costing +0.15 µs (WS) and +1.31 µs (WSS) of paired `user` per message.
Earlier micro-rounds on the WS cell put the gap at +0.16 µs at 64 B and +0.19 µs
at 4 KiB — a fixed per-message cost, not payload work.

## What has already been ruled out for those ~0.16 µs

Each of these was measured, not argued:

| Hypothesis | Verdict | Evidence |
|---|---|---|
| Send-side payload copy (uWS uses `writev` with 2 iovecs) | no | gap is +0.160 us at 64 B vs +0.190 at 4 KiB; 4 KiB of copying would be worth 0.15-0.2 us, so 64 B would drop near zero |
| One malloc per message | no | 20 000 echoes -> 1 067 mallocs total (0.053/msg) |
| Extra syscalls | no | 0.54 vs 0.52 per message; `epoll_ctl` MOD is 0 for uvpp; both batch ~5 messages per read/write |
| Oversized awaiters | no | `ReadViewOp` 96 B + `WriteOp` 80 B = a few dozen cycles, not 416 |
| Batched append instead of a per-message `uv_try_write` (2026-12-28) | **no: the per-message send is 5x worse** | WS plain, same regression script, adjacent windows: batched 445.7k qps / 1.78 us per message, per-message `uv_try_write` of the two segments 103.4k / 3.31 us. uWebSockets moved 439.6k -> 257.1k across the same two windows (host drift 1.7x), so normalised the per-message send still loses ~2.5x on this box. A syscall here costs more than copying 4 KiB, which is why the batch buffer (0.15 `write` calls per message) stays |

The residual is pure user-space instruction and memory traffic. Splitting it
further needs a sampling profiler (`perf`) on a frequency-locked host; the
reference host has neither, which is why micro-optimisation stopped there.

### Where it actually was (2026-12-28)

The `UVPP_WS_PROF` rdtsc buckets - which only time spans with no `co_await`
inside them, so a span never measures another connection's waiting - put the
0.47 us somewhere specific. 4 KiB echo, 320 000 messages, cycles divided by the
TSC frequency:

| bucket | before | after wide-vector unmask |
|---|---|---|
| `peek` (frame head + unmask) | 0.474 us | **0.329 us** |
| `write` (header build + batch append) | 0.173 us | 0.153 us |
| `sum` (= measured user CPU 0.61 us) | 0.646 us | **0.477 us** |

So the gap was the unmask loop, not the send side that four hypotheses above
were chasing. Standalone ceiling on the same box, 4 KiB XOR in place: 8-byte
loop 167.9 ns, SSE2 74.2 ns, AVX2 70.9 ns. Hence `UnmaskAvx2` (32 B/step) and
`UnmaskSse2` (16 B/step) with runtime dispatch, 8-byte loop kept for
`key_offset != 0` and payloads under 64 B. Pairwise: 102.9% (user delta +0.470)
-> 105.6% (+0.310).

### gzip: what the remaining user time is made of, and three things that do not fix it

HTTP gzip is the cell with the largest absolute user time. Measuring
`uvpp::Compress(kGzip, 1024 B, level)` in isolation showed level barely matters
(5.63 us at level 1, 5.83 at level 6) - so a fixed cost dominates. It is
`deflateReset`:

| call | cost |
|---|---|
| `deflateReset` on the reused zlib-ng stream | **2.90 us**, independent of `windowBits` (9..15) and `memLevel` (1..8) |
| `deflateReset` on system zlib 1.2.11, `memLevel` 8 | 1.53 us |
| `deflateReset` on system zlib 1.2.11, `memLevel` 1 | 0.14 us |
| `memset` of 100 KiB, for reference | 2.15 us |

zlib-ng allocates and clears its full table set at every reset regardless of
`memLevel`, so the reset is ~135 KiB of zeroing on a bandwidth-bound core. Three
ways around it were measured and rejected:

- `deflateResetKeep` + an empty `Z_FULL_FLUSH`: 5.703 vs 5.688 us, no gain
  (`Z_FULL_FLUSH` runs `CLEAR_HASH` itself), and the resulting stream does not
  inflate on its own, so it is also wrong.
- Lower `memLevel` or `windowBits` for small bodies: no effect on the reset.
- Linking system zlib instead: its reset is up to 20x cheaper, but its level-6
  compress is slower at production sizes, which is why zlib-ng is linked at all.

Conclusion: for the gzip cells the remaining user time is the compressor itself
(~3.3 us of deflate for 1 KiB) plus that reset; there is no lever left that keeps
the stream correct and the ratio unchanged. The cell still wins on QPS (~131%)
and on total CPU, because both its user time and - by a wide margin - its sys
time are lower than nginx's; the earlier claim that our deflate was the more
expensive of the two came from a window in which nginx was answering 404 (see
"Judging the HTTP four cells").

### Judging the HTTP four cells (2026-12-28)

`pairbench.sh` only speaks WebSocket, which is why the HTTP cells kept their old
baseline: the first attempt to pair them returned "noise too large" on all four.
The harness is now written for HTTP too, with the same rules - server pinned to
cpu0, client to cpu1, uvpp and nginx alternating **inside one window**, server CPU
from per-thread `schedstat` (`user`/`sys` split from `/proc/<pid>/stat`), 16
connections x 20 000 keep-alive requests x 1 KiB body, five pairs per cell. The
script is `scripts/pair-http.py` (`UVPP_BIN`, `UVPP_NGINX`, `UVPP_CERT`,
`UVPP_KEY`, `UVPP_DOCROOT` come from the environment); it rebuilds the document
root from the bench body, since `/dev/shm` is tmpfs. All four cells came back
judgeable:

| Cell | uvpp QPS | nginx QPS | QPS ratio | uvpp CPU/req | nginx CPU/req | CPU ratio | pair MAD |
|---|---|---|---|---|---|---|---|
| HTTP | 127,245 | 80,406 | 158% | 5.99 µs (2.62 u / 3.34 s) | 9.93 µs (3.16 u / 6.78 s) | 0.60x | 1,733 |
| HTTP gzip | 72,514 | 55,537 | 131% | 11.77 µs (8.00 u / 3.78 s) | 14.84 µs (8.28 u / 6.59 s) | 0.79x | 574 |
| HTTPS | 85,370 | 66,138 | 129% | 9.45 µs (5.59 u / 3.94 s) | 12.59 µs (5.88 u / 6.69 s) | 0.75x | 1,124 |
| HTTPS gzip | 56,402 | 46,494 | 121% | 14.90 µs (10.66 u / 4.28 s) | 18.36 µs (11.25 u / 7.09 s) | 0.81x | 663 |

Pair MAD is the median absolute deviation of the per-pair QPS difference; every
cell's difference is one to two orders of magnitude above it.

What the split says, and what it does not:

- **The win is led by `sys`.** uvpp spends 3.3-4.3 µs of system time per request
  against nginx's 6.6-7.1, from coalescing writes so one `write` covers many
  responses.
- **`user` is also lower in all four cells**: 2.62 vs 3.16 plain, 8.00 vs 8.28
  gzip, 5.59 vs 5.88 HTTPS, 10.66 vs 11.25 HTTPS+gzip. The gzip rows only became
  judgeable once the document root was restored - with it missing, nginx gzipped
  nothing and its `user` looked ~1.1 µs cheaper than ours.
- **A missing document root silently voids a window.** `/dev/shm` had been
  cleared, nginx answered 404 to every request, and the client counted each 404
  as a completed request: QPS stayed plausible while the gzip cells compared our
  compressed response against nginx's uncompressed error page. The harness now
  requests `/` before every pair and refuses the cell unless it decodes to
  exactly the bench body; with fidelity — a 404 window put one earlier baseline
  at 122,834 vs 87,459 (140%) and the guarded window at 127,245 vs 80,406 (158%),
  the guarded nginx landing where the original 78,942 baseline had it.
- **The arms drift, so only in-window ratios are quoted.** uvpp itself moved
  117.8k -> 122.8k -> 127.2k across windows on unchanged code paths.

## One request per connection (2026-12-28)

Every cell above is keep-alive, so none of them touches accept or teardown. A
real client often does: curl without a session, a health check, a serverless
invocation. That cell is now measured too - client pinned to cpu1, server to
cpu0, alternating uvpp and nginx inside one window, server CPU from per-thread
`schedstat`, 16 connections x 500 requests x 1 KiB body, three rounds.

| Round | uvpp | nginx |
|---|---|---|
| 1 | 22.01 us/conn, 19,349 qps | 22.31 us/conn, 20,550 qps |
| 2 | 21.51 us/conn, 19,906 qps | 22.37 us/conn, 20,460 qps |
| 3 | 21.30 us/conn, 19,973 qps | 22.23 us/conn, 20,330 qps |
| median | **21.51 us/conn** | 22.31 us/conn |

CPU 0.96x, QPS 97%. The QPS number is not a verdict on either server: the client
spends 17 us of CPU per connection of its own on this box, so the window is
client-bound and both arms sit at ~20k. What the cell does say is that the
connect/parse/respond/close path is not a weak spot - uvpp spends slightly less
CPU per connection than nginx.

The fix this cell produced: `Server::HandleConnection` resolved the peer address
(`getpeername` + formatting, one string allocation) for every connection, but the
string is only ever read by the access log. It is now resolved only when a sink or
request logging is on: median 22.32 -> 21.27 us/conn, 4 of 5 alternating pairs,
`user` 8.75 -> 7.50 us/conn (jiffy-quantised) while `sys` was unchanged.

**The ruler mattered more than the result.** Measuring the same cell with the
in-tree uvpp bench client (`--close`) reported 46.3 us/conn of *server* CPU
against nginx's 21.0 - a 2x deficit that is the client's behaviour, not the
server: the same server, measured by `benchmarks/http/connclose.c` (a 40-line
connect/write/read-to-EOF/close client), costs 21.4. So the cell is measured with
that reference client, which is checked in for exactly this reason. What the
2x consists of, and what it rules out:

| Probe | uvpp client | reference client | Reading |
|---|---|---|---|
| server CPU, same server | 46.31 us/conn | 21.35 us/conn | the deficit is client-shaped |
| server CPU, nginx | 20.96 us/conn | 22.33 us/conn | not a kernel-wide effect; nginx does not pay it |
| finish: read-to-EOF / head-only / RST (`SO_LINGER 0`) / `shutdown(SHUT_WR)` | - | 21.78 / 22.11 / 21.61 / 22.83 | the *closing mode* is not the trigger |
| syscalls per request (LD_PRELOAD) | accept4 1.00, read 1.00, write 1.00, setsockopt 1.00, epoll_ctl 1.00 | identical | not more syscalls |
| bytes per request (server side) | 73 in / 1138.84 out | 54 in / 1138.84 out | not more bytes; the client's own `bytes/request=73773` is its allocation accounting (it reports 74,098 against nginx too) |
| reference client at 8 / 16 / 32 / 64 connections | - | 21.9 / 21.5 / 21.1 / 22.0 us/conn | per-connection cost is flat in concurrency |
| uvpp client at 1 / 4 / 16 connections | 25.5 / 36.1 / 46.3 us/conn | - | the extra cost *scales with concurrency* |
| server fds at peak, 16 connections | 23 | 13 | the uvpp client leaves its sockets open after the reply, so the server retires ~10 extra sockets as later, separate events |

The cell is part of `scripts/bench-regression.sh` now: `UVPP_CLIENT_REF=1` makes
`scripts/pair-http.py` build and use `benchmarks/http/connclose.c` as the client,
so `sh scripts/bench-regression.sh http` prints the four keep-alive cells followed
by this one, with the same document-root and 200/length guards. Latest run:
**20.00 us/conn vs nginx 20.89 (CPU 0.96x), qps 100.7%** - the qps line is
client-bound on a 2-vCPU box and is printed for the record, not as a verdict.

Two further probes narrow it without closing it: making the bench client read
until FIN before closing (so its lifecycle matches the reference client's) does not
move the server number (45.5 vs 46.3 us/conn), and `ss -tan` shows the *same*
`TIME-WAIT` population (2,031 sockets) from both clients at the same point in the
run - so "the client closes late" is not the trigger either. What is left is a
pairwise effect between this client and this server: identical syscalls, identical
bytes, identical socket states, yet 2x the server's CPU. Isolating it needs `perf`,
which this box does not have, so the short-connection cell is judged with the
reference client (0.96x CPU, above) and the pair is recorded here as unexplained
rather than as a server regression.

## The WS client was the ceiling (2026-12-28)

Re-running the four WS cells surfaced a measurement bug, not a server change:
`benchmarks/ws/wsc.c` issued one `write()` per frame and a fresh read pass per
reply, which cost the *client* ~4.5 µs CPU per message and capped every
comparison at 250-270k QPS. Two runs of the same cell could disagree by 2x
(103% vs 292% on WS deflate) because what was being measured was the client.

The client now sends a whole pipeline with one `writev()` (the same pre-built
masked frame repeated in the iovec, zero copy) and parses replies from a
buffered frame reader; the TLS path keeps per-frame `SSL_write`. Client CPU per
message drops to 1.1-2.2 µs. Four cells, 5 alternating pairs each, 16
connections x 16-deep pipeline, 4 KiB payload, zlib-ng linked:

| Cell | uvpp QPS | uWS QPS | QPS | uvpp user / sys | uWS user / sys | CPU |
|---|---|---|---|---|---|---|
| WS | 448,401 | 436,646 | 105% | 0.62 / 1.12 | 0.47 / 1.19 | 1.05x |
| WS deflate | 136,176 | 55,545 | 243% | 6.19 / 0.56 | 16.88 / 0.62 | 0.39x |
| WSS | 119,298 | 115,264 | 109% | 4.56 / 2.28 | 3.25 / 2.97 | 1.10x |
| WSS deflate | 118,219 | 52,016 | 226% | 7.12 / 0.88 | 17.66 / 1.00 | 0.43x |

With the client out of the way the two plaintext cells are level (105% and
109%), not 99% / 147%: they are decided in user space (+0.15 µs WS, +1.31 µs
WSS) while `sys` stays lower than uWebSockets'. The compressed cells keep their
2.2-2.4x QPS lead at 0.39-0.43x the CPU.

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

Measured on this 2-vCPU host (`examples/web/pooled_ws_server.cc` for uvpp,
`uws_echo` processes for uWebSockets; WS echo 4 KiB, 32 connections x 32-deep
pipeline, nothing pinned - workers and client share the two cores):

| Workers | uvpp QPS | CPU per message | worker CPU split | uWebSockets QPS |
|---|---|---|---|---|
| 1 | 446k | 1.80 µs | - | 419k |
| 2 | 509k (+14%) | 1.98 µs | 53 / 47 | 469k |

Both workers bind one endpoint with `reuse_port = 1`, all echoes go through
with `errors = 0`, CPU per message stays flat (1.80 -> 1.98 µs, so the pool adds
nothing to the per-connection path) and SO_REUSEPORT hashes connections evenly
(53/47). The slope is small because the client shares the same two cores: per
message the box spends 1.98 (server) + 1.13 (client) µs, so two cores cap out
near 645k QPS and 509k is 79% of that. A 4-core-or-more box is still what a
scaling verdict needs; the acceptance test is QPS ~= N x single-worker with CPU
per request unchanged and the two workers' accept counts within a few percent
of 50/50.

### HTTP on the same shape (2026-12-28)

The HTTP server takes the same flag - `uvpp_bench_io_path --mode server --workers N`
- and `examples/web/pooled_http_server.cc` is the user-facing twin of the WS
example. nginx is configured with `worker_processes N` and `listen ... reuseport`,
which is its version of the same idea. 16 connections, 1 KiB body, nothing pinned,
alternating pairs inside one window, medians of three rounds of 96k requests:

| Workers | uvpp QPS | uvpp CPU/req | nginx QPS | nginx CPU/req | uvpp vs nginx |
|---|---|---|---|---|---|
| 1 | 60.8k | 6.91 µs | 47.1k | 10.03 µs | 129% QPS, 0.69x CPU |
| 2 | 62.6k | 7.49 µs | 49.3k | 12.09 µs | 127% QPS, 0.62x CPU |

Two things the table does say: the per-request CPU advantage does not depend on
the worker count (0.69x -> 0.62x, and under two workers uvpp computes a request
in 7.5 µs against nginx's 12.1), and the second worker costs uvpp 8% more CPU per
request against nginx's 21%. What it does not say is anything about scaling
slope: with the client on one of the two cores, a second worker mostly takes
time from the client (nginx's 2-worker QPS gain here is 5%, well inside the
+-15% window-to-window noise of this host). Same verdict as the WS table: a
4-core box or better is needed before the slope is worth quoting.

Both tables are the same acceptance test - QPS ~= N x single-worker, CPU per
request unchanged, worker accept counts within a few percent of 50/50 - and both
stop one machine short of being able to run it.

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

The client must be linked against zlib-ng for the deflate cells (system zlib
1.2.11 inflates ~4x slower and becomes the bottleneck):

```sh
cc -O2 -pthread -I/home/user/deps/zlib-ng/include -o wsc  wsc.c /home/user/deps/zlib-ng/lib/libz.a
cc -O2 -pthread -DWSC_TLS -I/home/user/deps/zlib-ng/include -o wscs wsc.c /home/user/deps/zlib-ng/lib/libz.a -lssl -lcrypto
PIPE=16 sh /home/user/pairbench.sh ws 0 1 5
```

## Window drift on the compressed cells (2026-12-28, second window)

The compressed rows measure differently in the evening than in the afternoon
window that produced the tables above: WS+deflate 109,486 qps / 8.81 us per
message (afternoon: 136,176 / 6.75), WSS+deflate 97,644 / 9.81 (afternoon:
118,219 / 8.00), while uWebSockets stays at 57,342 / 17.00 and 54,240 / 17.88.
The user-time split moves with it (our deflate: 6.19 -> 8.4 us `user` on WS,
7.12 -> 9.4 on WSS), and `sys` does not.

It is not a code regression: a worktree at `34afcb7` (before every web change of
this round) rebuilt with the same flags measures 8.81 / 8.96 / 8.83 us on the WS
deflate cell against the current binary's 9.24 / 8.90 / 8.93, alternating in one
window. Whatever moved is below the granularity this box can see; quote the
compressed rows as a range (1.8-2.4x) until a host with perf can attribute it.

What did move on purpose, measured in the same window: the compression library.
Same WS+deflate cell, current binary against zlib-ng **8.97 us** per message,
same tree built without `UVPP_ZLIB_PREFIX` (distro zlib 1.2.11) **14.7 us** -
uWebSockets links the latter, which is a real part of the compressed-cell margin
and is now stated in the README rather than left implicit.
