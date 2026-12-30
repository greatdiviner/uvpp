# uvpp

**A C++23 coroutine network stack built on libuv.** Handles are `std::shared_ptr`-owned and close on destruction; the coroutine layer (`Task` / `Channel` / `WaitGroup` / `UVPP_GO` / `UVPP_DEFER` / `Select`) reads like Go; **the library never uses C++ exceptions** — errors are libuv's negative error codes and `uvpp::Result<T>`, nothing else.

One API for TCP, UDP, Unix pipes, KCP, HTTP/1.1, WebSocket, TLS, DTLS 1.2, ICE / STUN / TURN (IPv4 *and* IPv6, including IGDv2 firewall pinholes), NAT-PMP / PCP, a small request/response + notification RPC, a signaling channel and a PCDN block cache — plus the service-layer pieces around them: rate limiting, circuit breakers, FEC, quality probes, metrics / tracing / structured logs, and S3, Consul, Elasticsearch and Prometheus remote-write clients.

[中文](README.zh-CN.md) · [Full API reference](docs/API-REFERENCE.md) · [Design](docs/DESIGN.md) · [Benchmarks](docs/BENCH-IO-PATH.md) · [Eight-scenario method](docs/BENCH-E2E.md) · [Changelog](CHANGELOG.md)

## At a glance

- **What it is**: not "another RAII wrapper for libuv", but a coroutine-first network stack — one `Stream` / `Client` / `Server` / `Session` shape across six transports, one error model (`int` codes + `Result<T>`, zero exceptions, enforced in CI), and protocol layers (HTTP/1.1, WebSocket, KCP, TLS, RPC) on top of the same loop.
- **Fifteen modules, one dependency**: `core` (coroutines, buffers, codecs, `LoopPool`), `platform` (OS, async FS, DNS, process, interfaces), `transport` (TCP/UDP/pipe/KCP/TLS/DTLS), `web` (HTTP/1.1 + WebSocket), `p2p` (ICE/STUN/TURN, NAT, IPv6), `rpc`, `signaling`, `pcdn`, `config`, `registry`, `proto`, `store`, `resilience` (rate limit, breaker, FEC, quality), `observability` (metrics, tracing, logger), `integrations` (S3/Consul/ES/Prometheus). libuv is the only third-party runtime dependency.
- **Where it wins**: against the strongest competitor *in each scenario*, on eight measured workloads it is ahead in six (**121%–243% QPS**) and level in two (105% and 109%). In **every** scenario it spends less CPU per request than the competitor, or the same: **0.39x–1.10x**.
- **Biggest margins**: WebSocket/WSS with `permessage-deflate` is **2.3–2.4x** uWebSockets at **0.39–0.43x** its CPU; plain HTTP/1.1 keep-alive is **158%** of nginx at **0.60x** its CPU.
- **Why**: the wins are made of syscalls, not micro-tricks. uvpp coalesces writes (one `write` covers many responses) and reads straight out of libuv's buffer, so `sys` time is **3.3–4.3 µs/request against nginx's 6.4–7.7 µs**; on compression it honours the `no_context_takeover` the client actually asked for, which uWebSockets does not.

## Main modules

Every module has its own umbrella header (`<uvpp/core.h>`, `<uvpp/web.h>`, ...); include only the modules you need, or `<uvpp/uvpp.h>` for the full stack. Optional modules are gated by their build flags and never pull new dependencies into the core.

| Header | Module | What it provides |
| --- | --- | --- |
| `core` | Coroutine runtime & primitives | `Task`/`Channel`/`Select`/`WaitGroup`/`UVPP_GO`, `Loop`/`LoopThread`/`LoopPool`, buffers, codecs, TLV, `Stream` base, dialer/resolver, DNS cache, metadata store |
| `platform` | OS & filesystem adapters | Async `Fs`/`File`, `Process` spawn, DNS resolver, network interfaces, OS facts, CSPRNG (`Random`), socket options, URL helpers |
| `transport` | Transports & connection engine | Unified stream/datagram facades for TCP, UDP, Unix/Windows pipes, KCP (64-bit conv, migration, auth), TLS, DTLS; retry/racing dialer, transport manager/router, QoS, path MTU, metrics, `SO_REUSEPORT` scaling |
| `web` | HTTP/1.1 & WebSocket | HTTP client/server, `http::Service` routing, static/Range/ETag content, compression & filters, connection pool; WebSocket client/server with `permessage-deflate`; no HTTP/2 or HTTP/3 |
| `p2p` | NAT traversal & P2P data path | ICE (RFC 8445), STUN client/responder (RFC 5780), TURN client, NAT-PMP/PCP/UPnP, IPv6 SSDP/IGDv2 pinholes; P2P mux/transport/negotiation; shared UDP socket with 2-byte protocol prefix and optional picoquic/ngtcp2 backends |
| `signaling` | Signaling & access control plane | Signaling channel/session with seq/ack continuation and offline queue; router, discovery, cluster, policy, query, WSS gateway; access/session service, endpoint-list scheduling and catalog sync |
| `pcdn` | PCDN data plane | Block/piece/resource catalog and `file_id`, cache source, scheduler, node server, deploy task/dispatcher, transfer/download, heat aggregation |
| `config` | Configuration center | `config::` entries with namespaces/versions; in-memory and PostgreSQL authority plus optional Redis cache projection |
| `registry` | Service registry & leases | In-memory/Redis registry, node info and provider, `LeaseManager` heartbeat/registration/deregistration, discovery events and `EndpointList` inputs |
| `proto` | Shared control-plane schema | Single `proto/uvpp/v1` schema tree and envelope/registry codec shared by PCDN and signaling backends (built with `UVPP_PROTOBUF=ON`) |
| `store` | Database client plugins | Optional Redis RESP2 client and PostgreSQL libpq pool/transactions/timeouts; core `MetadataStore` (`Memory`/SQLite/SQLCipher) lives in `core/store.h` |
| `resilience` | Resilience & quality controls | Token-bucket rate limiting, circuit breaker, FEC, bandwidth estimator, link quality/probes, traffic tap/throttle |
| `observability` | Metrics, tracing & logging | Prometheus-compatible metric registry/sinks, trace/span context propagation, structured crash-safe logger (detailed below) |
| `integrations` | External service clients | Optional S3 (SigV4), Consul, Elasticsearch, Prometheus remote-write; JSON scanner, Snappy and protobuf wire helpers |
| `rpc` | Lightweight RPC | Request/response + notification RPC over any uvpp `Stream`, sharing the same loop and error model |

### Logging (`observability/log.h`)

`uvpp::log` is a structured, crash-safe logger built into the same library, with no extra runtime dependency:

- **Structured records and context**: `Record` carries level, timestamp, thread/process identity, source location, trace/span/request/node fields and structured key-values; `Field(...)`, `ContextScope` and `ScopedField` make structured logs one line, and every record can be rendered as text or NDJSON/OTel JSON.
- **Two sinks, one contract**: `ConsoleSink` writes to platform logs (Android logcat / iOS os_log) or stdio with TTY colors; `FileSink` is the only file sink and owns flat `<module>.<process>.<yyyymmdd>.<seq>.log` files, crash-safe mmap WAL recovery, per module×process quota rotation and asynchronous zip/gzip archiving with zero dropped lines; `MemorySink` and custom `Sink` are drop-in alternatives.
- **Ergonomic call styles**: `UVPP_LOG_*` accepts structured fields, `UVPP_LOGF_*` does compile-time checked printf formatting with lazy arguments, `UVPP_LOG_STREAM_*` offers `<<` syntax, `UVPP_LOG_ONCE_*` and `UVPP_LOG_EVERY_N_*` throttle noisy loops, and `UVPP_LOG_COMPILE_LEVEL` strips lower levels at compile time; `Logger::Enabled()` / `Flush()` and `log::Flush()` cover guards and shutdown.
- **Multi-process routing**: use a stable process name (`main`, `worker`, ...) rather than PID; `RouterSink` / `SetupProcessLogger` route by process × module prefix into the same flat directory with `{process}`/`{date}` templates, preserving filename stability across restarts.
- **Fast path without giving up safety**: lock-free per-thread WAL cursors, message-only direct formatting, cached process identity and background flush/compression; in the 200k×32B benchmark a single-thread message-only file write takes about 3.5–4.7 ms and gzip rotation about 6–8 ms on a 2-vCPU VM.

```cpp
#include <uvpp/observability/log.h>
#include <uvpp/observability/log_route.h>

uvpp::log::ProcessLoggerOptions opts;
opts.process_name = "worker";
opts.directory = "logs";
uvpp::log::RouteSpec net;
net.modules = {"net.", "conn."};
net.file.file_bytes = 1u << 20;
net.file.quota_bytes = 3u << 20;
opts.routes.push_back(net);
auto handle = uvpp::log::SetupProcessLogger(opts).value();

uvpp::log::ContextScope ctx{uvpp::log::LogContext{.request_id = "req-7"}};
UVPP_LOG_INFO("net.kcp", "conv migrated", uvpp::log::Field("conv", 42));
UVPP_LOGF_WARN("net.kcp", "retry=%d rtt=%.2fms", attempt, rtt_ms);
UVPP_LOG_STREAM_INFO("net.kcp") << "fd=" << fd << " state=ready";
```

## Measured performance

One 2-vCPU VM, single core each, loopback, server on cpu0 and client on cpu1 (`taskset`), three alternating rounds **inside one window**, medians. CPU is the server process's own `user`+`sys` from `/proc`, divided by completed requests.

| Scenario | uvpp QPS | Competitor QPS | QPS | uvpp CPU/req | Competitor CPU/req | CPU |
| --- | --- | --- | --- | --- | --- | --- |
| HTTP/1.1 keep-alive, 1 KiB | **127,245** | nginx 1.18 80,406 | **158%** | **5.99 µs** | 9.93 µs | **0.60x** |
| HTTP/1.1 + gzip, 1 KiB | **72,514** | nginx 1.18 55,537 | **131%** | **11.77 µs** | 14.84 µs | **0.79x** |
| HTTPS keep-alive, 1 KiB | **85,370** | nginx 1.18 66,138 | **129%** | **9.45 µs** | 12.59 µs | **0.75x** |
| HTTPS + gzip, 1 KiB | **56,402** | nginx 1.18 46,494 | **121%** | **14.90 µs** | 18.36 µs | **0.81x** |
| WebSocket echo, 4 KiB frame | **448,401** | uWebSockets 436,646 | **105%** | 1.74 µs | **1.66 µs** | 1.05x |
| WebSocket + permessage-deflate, 4 KiB | **136,176** | uWebSockets 55,545 | **243%** | **6.75 µs** | 17.50 µs | **0.39x** |
| WSS echo, 4 KiB frame | **119,298** | uWebSockets 115,264 | **109%** | 6.84 µs | **6.22 µs** | 1.10x |
| WSS + permessage-deflate, 4 KiB | **118,219** | uWebSockets 52,016 | **226%** | **8.00 µs** | 18.66 µs | **0.43x** |

`user` / `sys` split, µs per request (the columns above are their sum):

| Scenario | uvpp user | uvpp sys | Competitor user | Competitor sys |
| --- | --- | --- | --- | --- |
| HTTP/1.1 keep-alive | 2.62 | 3.34 | 3.16 | 6.78 |
| HTTP/1.1 + gzip | 8.00 | 3.78 | 8.28 | 6.59 |
| HTTPS keep-alive | 5.59 | 3.94 | 5.88 | 6.69 |
| HTTPS + gzip | 10.66 | 4.28 | 11.25 | 7.09 |
| WebSocket echo | 0.62 | 1.12 | 0.47 | 1.19 |
| WebSocket + deflate | 6.19 | 0.56 | 16.88 | 0.62 |
| WSS echo | 4.56 | 2.28 | 3.25 | 2.97 |
| WSS + deflate | 7.12 | 0.88 | 17.66 | 1.00 |

How to read those numbers:

- Every row is the **median of alternating pairs inside one window** — uvpp and the competitor interleaved, so both arms see the same host conditions; all eight rows are the 2026-12-28 window - the four WebSocket/WSS rows measured with the batched client, the four HTTP/HTTPS rows with the HTTP pair harness (see "Latest re-check" below). **Numbers from different windows are not comparable**: this VM's per-request cost drifted by more than 2x within a single day (same binary, same competitor), so only ratios measured side by side mean anything.
- The nginx column is only fair with its document root on **tmpfs**. nginx 1.18 does not enable `open_file_cache` by default, and on an overlay filesystem each request pays `stat`+`open`+`read`+`close`, which buries the engine and reports 1,390 QPS; the same nginx on tmpfs reports 80,406.
- **The two plaintext WebSocket rows are the only ones level rather than ahead** (105% and 109% QPS), and both are decided in user space, not in syscalls: uvpp's `sys` is lower than uWebSockets' (1.12 vs 1.19 on WS, 2.28 vs 2.97 on WSS), while the frame layer and the echo loop cost +0.15 µs (WS) and +1.31 µs (WSS) of `user` per message. Compressed WebSocket, where the deflate loop dominates, is 2.3–2.4x ahead.
- HTTP wins are led by `sys`: **3.3–4.3 µs/request versus nginx's 6.6–7.1 µs**, from coalescing writes so one `write` covers many responses; `user` is also lower in all four cells (2.62 vs 3.16 plain, 8.00 vs 8.28 gzip, 5.59 vs 5.88 HTTPS, 10.66 vs 11.25 HTTPS+gzip).
- Compression wins are semantic rather than accidental: with `no_context_takeover` (what browsers request, and uvpp's default) every message needs a clean zlib window; uvpp honours that, uWebSockets keeps the sliding window instead, which is cheaper and not what the client asked for. Even so uvpp is faster on both `user` and `sys`.
- io_uring was measured and rejected (1.23x peak, 0.95x median on sockets), so the transport was not replaced. Going past these numbers means changing the premise: more cores (`LoopPool` + `UV_TCP_REUSEPORT`, code path already there) rather than more micro-optimisation.
- Beyond the eight scenarios, measured in an earlier window: raw TCP echo 64 B round trip **220,517 QPS** against a hand-written epoll reference (~200 lines of C) 134,375 QPS, **164%**. Method and raw per-round data: [`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md).

### Latest re-check (2026-12-28)

The re-check first found that the **benchmark client was the ceiling**. `benchmarks/ws/wsc.c` issued one `write()` per frame and one read pass per reply (~4.5 µs client CPU per message), so throughput stopped at 250–270k QPS no matter how fast the server was — which is why earlier re-checks of the same four cells disagreed with each other (103% / 292% / 147% / 303%). The client now batches the whole pipeline into one `writev()` (the same pre-built frame repeated in the iovec, so nothing is copied) and parses replies from a buffered reader; client CPU falls to 1.1–2.2 µs per message, and the four WebSocket rows above are what the cells look like when the server, not the client, sets the pace. Five alternating pairs per cell, 16 connections x 16-deep pipeline, 4 KiB payload.

The HTTP half is judged now: `pairbench.sh` only knew the WS client, so the four HTTP cells were re-measured with an HTTP pair harness (same shape: server on cpu0, client on cpu1, alternating uvpp/nginx inside one window, per-thread `schedstat` for CPU, five pairs of 16 connections x 20 000 requests). All four came back judgeable, with a pair-to-pair MAD of 583-1,486 QPS against differences of 9,500-50,000: **HTTP 158%**, **HTTP+gzip 131%**, **HTTPS 129%**, **HTTPS+gzip 121%**. One earlier pass of that harness was void and is why the script now checks a request before every pair: `/dev/shm` had been cleared, so nginx answered 404 to every request - the client still counted them, and the gzip cells compared our compressed response against nginx's uncompressed error page. With the document root restored (same 1 KiB body of `x`) nginx sits at 80.4k on plain HTTP, in line with the 78.9k of the original baseline; only in-window ratios are quoted.

### Second window, same day (2026-12-28, evening)

The eight cells were re-run later with the checked-in regression script
(`sh scripts/bench-regression.sh all`) after the ruler work: **HTTP 152.5%**
(CPU 0.62x), **HTTP+gzip 129.9%** (0.81x), **HTTPS 128.4%** (0.77x),
**HTTPS+gzip 115.1%** (0.85x), **WS 101.4%** (1.10x), **WS+deflate 191%**
(0.52x), **WSS 102.7%** (1.12x), **WSS+deflate 180%** (0.55x). The verdict does
not change - ahead everywhere, level on the two plaintext cells - but the
compressed rows are lower than in the table above, and that difference is worth
recording rather than hiding:

- Our deflate cost on the compressed rows moved from 6.2 to 8.4 us of `user` per
  message (WS) and 7.1 to 9.4 us (WSS), while uWebSockets stayed at 16-17 us.
  Rebuilding this repository at `34afcb7` - before any of this round's web
  changes - reproduces **today's** numbers exactly, so it is not a code
  regression; it is host state this box does not expose (no perf, and `rdtsc`
  costs ~1 us here, which makes the in-tree profilers unusable - see
  `docs/PERF-NEXT.md`). Read the compressed rows as **1.8-2.4x** rather than as a
  single figure.
- Part of that advantage is the compression library, and it is worth stating:
  the same WS+deflate cell costs **8.97 us per message against zlib-ng and
  14.7 us against the distribution's zlib 1.2.11**, while uWebSockets links the
  latter. uvpp builds against the `third_party/zlib-ng` git submodule by default
  (`UVPP_ZLIB_PROVIDER=system` switches to a system zlib, which gives back the
  slower number), so the comparison is not all algorithm.

Two workers on this 2-vCPU box (`examples/web/pooled_ws_server.cc`, `LoopPool` + `SO_REUSEPORT`, WS echo 4 KiB, 32 connections x 32-deep pipeline): 1 worker 446k QPS, 2 workers 509k QPS (+14%), CPU per message flat at 1.80 vs 1.98 µs, worker CPU split 53/47. uWebSockets' equivalent went 419k -> 469k. The slope is small because the client shares the same two cores: at 1.98 (server) + 1.13 (client) µs per message two cores cap out near 645k QPS, and 509k is 79% of that. A 4-core box is still what a scaling verdict needs (`docs/BENCH-E2E.md`). Both pooled examples now drain on `SIGTERM` - stop accepting, send close `1001` or half-close, wait out `--grace-ms`, then stop the worker - and `scripts/scale-matrix.sh` runs the 1x1 / 1xN / Nx1 / NxN shapes against one port (`docs/SCALING.md`).

## QUIC: the P2P data path, and which stack to pick

QUIC lives only on the P2P data path (`p2p`, `P2pQuicBackend`): it shares one raw UDP socket with STUN and KCP, so a 2-byte prefix is inserted before every QUIC payload — byte 0 is a magic that keeps it from colliding with STUN's standard header, byte 1 is the protocol type used to route the payload (KCP, QUIC, ...). The stack never sees the prefix: the socket owner adds it on send and strips it before `FeedDatagram()`. Signaling and every other transport run over TCP/TLS-TCP/UDP/KCP/pipe/WebSocket (browsers join through the WSS gateway); the msquic-based `quic::Client` / `quic::Server` / `quic::Session` transport has been removed.

Two interchangeable backends sit behind `P2pQuicBackend` for the P2P role — picoquic and ngtcp2. Neither owns a socket, each is off by default (build flags `UVPP_PICOQUIC` / `UVPP_NGTCP2`), and both have the same shape: inbound via `FeedDatagram()`, outbound via the `Attach().send` callback (`docs/QUIC-SHARED-SOCKET.md`). Their sources are git submodules (`third_party/picotls`, `third_party/picoquic`, `third_party/ngtcp2`): after `git submodule update --init --recursive` CMake builds them in tree. Both run TLS through the same picotls on OpenSSL 3, the library `UVPP_TLS` already links — one TLS stack, one libcrypto, no BoringSSL.

### Which stack to pick

`uvpp_bench_quic_backends` (built with `UVPP_BUILD_BENCHMARKS=ON` and at least one backend) puts the backends in one process with **no socket in the loop**: each side's `send` queues the datagram, and the next round feeds it to the peer through `FeedDatagram()`. What it measures is the adapter plus the QUIC stack's own CPU cost — TLS 1.3 record layer, framing, ACKs, stream bookkeeping — and nothing else. It is not a network benchmark.

Method: 16 MiB one-way stream, 16 KiB chunks, 2-vCPU VM, 5 rounds alternating A B A B (background load on this box drifts 2–3x over a minute, so a block-per-backend order would compare different machines); the best round per backend is shown.

| Backend | Throughput | CPU per MiB | Relative CPU | 16 MiB datagrams | wire/pay | Active path migration |
| --- | --- | --- | --- | --- | --- | --- |
| **ngtcp2** | **125.8 MiB/s** | **7.7 ms** | **1.00x** | 16 012 | 1.045 | yes |
| picoquic | 62.6 MiB/s | 13.4 ms | 1.74x | 14 941 | 1.032 | yes |

**Verdict: ngtcp2 first, picoquic second.** Read the ratios, not the absolute numbers: absolute values move with the host's background load, while the ordering and the ~1.7x CPU gap held across repeated alternating runs. ngtcp2's numbers use `P2pNgtcp2Options::ack_thresh = 16`: with ngtcp2's default 2, the same day's A/B measured 87.6 MiB/s, 11.2 ms/MiB, 22 442 datagrams and wire/pay 1.070, because one standalone ACK datagram is sent per couple of data packets. Both sit behind the same `P2pQuicBackend` interface, so choosing is a one-line change. A third stack, xquic, was measured the same way at 3.60x ngtcp2's CPU (9.9 MiB/s, 100.0 ms, no proactive path migration) and has been removed from the tree; the bench also found and fixed two real bugs (ngtcp2 never returned flow-control credit, xquic stranded data queued past one window), see section 8 of `docs/QUIC-SHARED-SOCKET.md`.

## How it differs from other libraries

In one line: **a C++23 coroutine network stack on top of libuv**, not "yet another RAII wrapper". Beyond TCP/UDP/pipe/KCP/HTTP/WS it ships ICE/STUN/TURN traversal, a signaling channel and a PCDN block cache — three things the C++ ecosystem has no drop-in replacement for. The mental model is Go's: `net.Dialer` maps to `Dialer`, `pion` to `ice::Agent`, `http.Server` to `http::Server`.

| What you might use instead | What it is good at | How uvpp differs |
| --- | --- | --- |
| **uvw** | RAII wrappers for libuv, header-only, C++17 | uvpp adds coroutines (`Task`/`Channel`/`WaitGroup`/`UVPP_GO`), a uniform `Client`/`Server`/`Session` facade across six transports, HTTP/WS/KCP, ICE and signaling |
| **Boost.Asio (+ Beast)** | Mature reactor, executors and ecosystem; HTTP/WS via Beast | No template-expansion tax; one error model only (`int` error codes + `Result<T>`, no exceptions anywhere, enforced in CI); KCP and NAT traversal built in, which Asio makes you assemble yourself |
| **Drogon / Pistache** | Batteries-included HTTP frameworks (routing, ORM, templates, AOP) | uvpp is transport and protocol only, no ORM or templates; in exchange it gives you pipe/KCP/UDP/WS and NAT traversal, which Drogon does not |
| **libjuice / libnice + coturn** | ICE, TURN, plain C | uvpp includes ICE (RFC 8445), RFC 5780 mapping/filtering behavior discovery, IPv6 SSDP discovery with IGDv2 pinholes, NAT-PMP/PCP and a TURN client, sharing one coroutine layer and one error model with signaling and transports |
| **brpc / gRPC** | Rich RPC frameworks with IDL, streaming and code generation | uvpp ships a small request/response + notification RPC that runs over any `Stream` (TCP, KCP, TLS, pipe) with no protobuf or HTTP/2 machinery — enough for internal control channels, and it shares the loop with the data path |
| **Assembled from libraries** | Prometheus client, S3 SDK, Consul client, log library, each with its own loop and thread pool | uvpp's `observability` and `integrations` modules are the same coroutine stack: metrics with a scrape endpoint, tracing, structured/MMAP logs, S3 (SigV4), Consul, Elasticsearch and Prometheus remote-write, all on the loop you already run |
| **Seastar** | Share-nothing maximum throughput | uvpp uses a libuv loop + `LoopPool` (one `SO_REUSEPORT` listener per worker), runs on Windows/macOS/iOS/Android, and needs no kernel tuning |
| **nginx / raw epoll** | Mature, stable, dependency-free HTTP server and event loop | uvpp is **149%** of nginx on single-core HTTP at **0.64x** the CPU, and **164%** of a hand-written epoll reference on raw echo (previous section) — and the same codebase can add WebSocket, a custom binary protocol and NAT traversal |

**Do not use uvpp if**:

- you only need an HTTP server — Drogon has a wider feature surface, or just use nginx;
- you need HTTP/2 or HTTP/3 — only HTTP/1.1 and WebSocket are here (QUIC itself was evaluated and measured in `docs/QUIC-EVAL.md`, and two interchangeable P2P backends — picoquic and ngtcp2 — share the one UDP socket, but both are off by default);
- your toolchain is stuck on C++17 — without coroutines uvpp's main value is gone, use uvw;
- you need multi-core linear scaling of throughput — one core is already at the ceiling (`docs/BENCH-IO-PATH.md`); go further with `LoopPool` + `SO_REUSEPORT` across processes, or move to the io_uring / Seastar line;
- you need 100k connections on Windows — supported, but only Linux x86_64 has been load-tested (`docs/HTTP-WS-TLS-AUDIT-FINAL.md`).

## Where it fits

- **Long-connection gateways / front ends**: HTTP/1.1, WebSocket and your own binary protocol on one loop, with a `Session`/`GracefulStop` shell to wind down.
- **P2P and NAT traversal**: ICE (RFC 8445), STUN behavior discovery (RFC 5780), a TURN client, NAT-PMP / PCP, IPv4 **and** IPv6 SSDP discovery (the firewall ST over `ff02::c`, IGDv2 `AddPinhole` / renewal / release) — no libjuice + coturn assembly required.
- **More than one core**: `LoopPool` + `UV_TCP_REUSEPORT` puts one listener per worker on the same port; `examples/web/pooled_ws_server.cc` is the echo server from the benchmarks with those two lines added (`--workers N`). `examples/web/pooled_http_server.cc` is the HTTP one, and `uvpp_bench_io_path --mode server|ws-echo --workers N` brings the same shape to the benchmarks: two HTTP workers on this 2-vCPU box hold 0.62x nginx's CPU per request (7.49 vs 12.09 µs) at 127% of its QPS.
- **Service plumbing**: circuit breakers, token-bucket rate limits, bandwidth estimation, FEC, quality probes and traffic shaping live in `resilience`; metrics, tracing and structured logs in `observability`; they all run on the same loop and none of them needs a thread pool.
- **Servers with your own protocol**: `tlv` tagged-field codec, `Codec` framing, filter chains, KCP reliable UDP transport — all behind the same `Stream` abstraction as TCP.
- **Consistent cross-platform**: Windows x86_64, Linux x86_64/aarch64, Android arm64-v8a, macOS arm64, iOS arm64 — one CMake setup.
- **Go-style C++**: `Task` / `Channel` / `Select` / `Context` / `ErrGroup` / `WaitGroup`, coroutine frames destroyed with their scope.
- **PCDN and signaling**: signaling channel, resource catalog sync, node block cache and scheduler, two-level verification — all implemented in the repo.

## Requirements and platforms

- Language / compilers: **C++23**, GCC ≥ 11, Clang ≥ 16, MSVC ≥ 19.35 (VS 2022 17.5); below that, configure fails with a plain-language error. The default build has no third-party dependency besides libuv; optional features use the submodules listed under [Third-party dependencies](#third-party-dependencies). The library target compiles with `-fno-exceptions` / `/EHs-c-` by default.
- libuv: **v1.53.0** (CMake default, override with `UVPP_LIBUV_TAG`); minimum 1.41.0.
- Platforms and architectures: Windows x86_64, Linux x86_64 / aarch64, Android arm64-v8a, macOS arm64, iOS arm64 (details in `docs/SUPPORTED_PLATFORMS.md`).

## Third-party dependencies

Everything optional is vendored under `third_party/` and built in tree by CMake: libuv (always), zlib-ng (compression), picotls + picoquic + ngtcp2 (QUIC data path), OpenSSL 3 (TLS/DTLS, the AEAD filters, QUIC crypto and SQLCipher), PostgreSQL (the optional libpq client), Protobuf 21.12 (optional `UVPP_PROTOBUF` control-plane layer: libprotobuf-lite + protoc) and simdjson 5.6.0 (JSON parsing for `UVPP_INTEGRATIONS`: single-header `simdjson.cpp`, compiled into uvpp) are git submodules pinned at fixed commits (`git clone --recursive` is the whole setup), while SQLite / SQLCipher / KCP stay as plain source files under `third_party/sqlite3`, `third_party/sqlcipher` and `third_party/kcp` (official amalgamation snapshots and the uvpp KCP 64-bit-conv fork). `pb` and `snappy` remain self-contained. The provider-switched ones share one `auto | vendored | system` pattern: `auto` builds the submodule in tree and only falls back to the host library when the submodule, or a tool its build needs, is missing.

| Dependency | Used by | Switch | In-tree build needs | Force the system copy with |
| --- | --- | --- | --- | --- |
| libuv | every transport | `UVPP_LIBUV_PROVIDER=auto\|fetch\|vendored\|system` | CMake | `system` |
| zlib-ng | HTTP/WS gzip, `uvpp::filter` | `UVPP_ZLIB_PROVIDER=auto\|vendored\|system` | CMake | `system` |
| OpenSSL 3.6 | TLS/DTLS, QUIC crypto, SQLCipher | `UVPP_OPENSSL_PROVIDER=auto\|vendored\|system` | perl + make (upstream's own Configure) | `system` |
| picoquic / ngtcp2 (+ picotls) | P2P QUIC data path | `UVPP_PICOQUIC` / `UVPP_NGTCP2`, `UVPP_*_ROOT` for a prebuilt prefix | CMake | external prefix |
| PostgreSQL 18 (libpq) | `UVPP_POSTGRES` store client | `UVPP_POSTGRES_PROVIDER=auto\|vendored\|system` | make + flex + bison (upstream's Git-checkout requirement) | `system` |
| SQLite / SQLCipher | metadata store, PCDN block cache | `UVPP_PLUGIN_STORE_SQLITE` / `UVPP_PLUGIN_STORE_SQLCIPHER` | vendored amalgamations (`third_party/sqlite3`, `third_party/sqlcipher`), plain source files | — |
| Protobuf 21.12 (`libprotobuf-lite` + `protoc`) | `UVPP_PROTOBUF` control-plane layer | `UVPP_PROTOBUF_PROVIDER=auto\|vendored\|system`; cross-compiling uses `UVPP_PROTOC_EXECUTABLE` for a host protoc | CMake | `system` |
| KCP (ikcp) | `UVPP_KCP` | vendored source + documented patch (`third_party/kcp`), plain source files | — | — |
| simdjson 5.6.0 | `UVPP_INTEGRATIONS` (`json_scan` / ES / Consul JSON) | submodule `third_party/simdjson` (single-header `simdjson.cpp` compiled into uvpp) | — | — |

The in-tree OpenSSL and PostgreSQL paths are POSIX-only: on Windows `auto` uses the system libraries (point CMake at them with your usual prefix variables, or pass `-DUVPP_OPENSSL_PROVIDER=system` / `-DUVPP_POSTGRES_PROVIDER=system`).

## Quick start

```bash
git clone --recursive <repo> && cd uvpp   # submodules for libuv/zlib-ng/OpenSSL/QUIC/PostgreSQL/Protobuf/simdjson; SQLite/SQLCipher/KCP are in-tree
cmake --preset linux-x64
cmake --build --preset linux-x64
ctest --test-dir build/linux-x64
```

CMake integration (FetchContent / `find_package` / `add_subdirectory`), the smallest examples, and the per-module API with threading rules are in [`docs/API-REFERENCE.md`](docs/API-REFERENCE.md); runnable examples live in `examples/`.

## Clocks and timers

uvpp exposes two monotonic clocks through `uvpp::clock` (`include/uvpp/core/clock.h`):

| Need | Clock | Example |
| --- | --- | --- |
| Protocol timeouts: KCP/QUIC retransmit, heartbeats, RTT, ICE/P2P probes, rate limits, graceful shutdown | `clock_type::uptime` (default; pauses during device sleep) | `Timer::Start(delay, cb)` / `Loop::RunAfter(delay, cb)` / `clock::uptime_ns()` |
| Business deadlines counted across sleep: session TTL, offline/deploy tasks, cache TTL | `clock_type::continuous` (keeps running during device sleep) | `Timer::Start(delay, cb, clock_type::continuous)` / `Loop::RunAfter(delay, cb, clock_type::continuous)` / `clock::continuous_ns()` |
| Logs and natural-time alignment | Wall clock | `UnixMillis()` / `FormatRfc3339()` |

```cpp
auto timer = uvpp::Timer::Create(loop.get(), {uvpp::clock_type::continuous, false});
timer->Start(std::chrono::minutes(30), []() { /* session expired */ });
auto caps = uvpp::clock::Capabilities();   // backend names + continuous_degraded
```

Clock reads return `Result<Nanos>` with a negative libuv error code on failure (never a fake zero). `continuous` timers are compensated at the start of the next loop iteration after a wake-up: one-shot timers fire once in deadline order, repeating timers coalesce missed periods to the next future period. No background wake-up is promised.

## Documentation map

| Document | Contents |
| --- | --- |
| [`docs/API-REFERENCE.md`](docs/API-REFERENCE.md) | Full API reference: error model, type suffixes and selection, capability table, per-module details and examples |
| [`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md) | Benchmarks: method, per-round numbers, syscall cost, ceiling and remaining headroom |
| [`docs/BENCH-E2E.md`](docs/BENCH-E2E.md) | The eight-scenario end-to-end matrix: workloads, `scripts/bench-regression.sh`, ratio-only baseline, and the three traps that invalidate a run |
| [`docs/SCALING.md`](docs/SCALING.md) | One port across cores and processes: the three supported shapes, what is per worker rather than per service, graceful drain, Windows limits, and the gaps left |
| [`docs/DESIGN.md`](docs/DESIGN.md) | Design contracts and trade-offs |
| [`docs/GO-COOKBOOK.md`](docs/GO-COOKBOOK.md) | Using the Go-style coroutine layer |
| [`docs/DEPLOYMENT.md`](docs/DEPLOYMENT.md) | Deployment and operation |
| [`docs/QUIC-EVAL.md`](docs/QUIC-EVAL.md) | QUIC stack evaluation |
| [`docs/SUPPORTED_PLATFORMS.md`](docs/SUPPORTED_PLATFORMS.md) | Platform support and baselines |
| [`docs/PLAN-PCDN-SERVICES.md`](docs/PLAN-PCDN-SERVICES.md) | PCDN control plane: seven services, batches S1–S8, Redis pools, landing records |
| [`docs/PLAN-CHAT-SERVICE.md`](docs/PLAN-CHAT-SERVICE.md) | Chat service on top of uvpp: one-shot identity, room lifecycle, batches P0–P4 |
| [`docs/PLAN-EVENT.md`](docs/PLAN-EVENT.md) | Event subscription convergence: `detail::Topic<T>`, coroutine streams and event-path rules |
| [`CHANGELOG.md`](CHANGELOG.md) | Release notes |

All documents below the README are currently written in Chinese.

## License

MIT, see `LICENSE`. uvpp statically or dynamically links libuv (MIT); binary distributions must include libuv's license notice. See `THIRD_PARTY_NOTICES.md` for details.
