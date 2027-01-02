# uvpp

**A C++23 coroutine network stack built on libuv: 158% of the baseline's HTTP QPS at 0.60x its CPU, 2.3–2.4x on compressed WebSocket, one dependency, zero exceptions.**

Handles are `std::shared_ptr`-owned and close on destruction; the coroutine layer (`Task` / `Channel` / `WaitGroup` / `UVPP_GO` / `UVPP_DEFER` / `Select`) reads like Go; **the library never uses C++ exceptions** — errors are libuv's negative error codes and `uvpp::Result<T>`, nothing else.

[中文](README.zh-CN.md) · [Quick start](#quick-start) · [Full API reference](docs/API-REFERENCE.md) · [Design](docs/DESIGN.md) · [Benchmarks](docs/BENCH-E2E.md) · [Changelog](CHANGELOG.md)

## Why uvpp

- **Speed, measured side by side.** Against the strongest baseline in each scenario — eight workloads, alternating pairs inside one window — uvpp leads in six (**121%–243% QPS**) and is level in two (105% and 109%), while spending **0.39x–1.10x** the CPU per request. The wins come from syscalls, not micro-tricks: writes are coalesced so one `write` covers many responses, requests are parsed straight from libuv's buffer (`sys` is **3.3–4.3 µs/request against the baseline's 6.6–7.1 µs**), and on compression uvpp honours the `no_context_takeover` the client actually asked for.
- **One API for the whole stack.** TCP, UDP, Unix pipes, KCP, HTTP/1.1, WebSocket, TLS, DTLS 1.2, ICE / STUN / TURN (IPv4 *and* IPv6, including IGDv2 firewall pinholes), NAT-PMP / PCP, a small request/response + notification RPC, a signaling control plane (access connection and session layers, endpoint-list scheduling, client-side transport race) and a PCDN block cache — plus the service-layer pieces around them: rate limiting, circuit breakers, FEC, quality probes, metrics / tracing / structured logs, and S3, Consul, Elasticsearch and Prometheus remote-write clients.
- **Fifteen modules, one dependency.** `core` (coroutines, timers and two monotonic clocks, bounded caches, buffers, codecs, `LoopPool`), `platform` (OS, async FS, resolver and `DnsCache`, process, interfaces), `transport` (TCP/UDP/pipe/KCP/TLS/DTLS), `web` (HTTP/1.1 + WebSocket), `p2p` (ICE/STUN/TURN, NAT, IPv6, shared-socket QUIC), `signaling`, `pcdn`, `config`, `registry`, `proto`, `store`, `resilience` (rate limit, breaker, FEC, quality), `observability` (metrics, tracing, logger), `integrations` (S3/Consul/ES/Prometheus), `rpc`. libuv is the only third-party dependency of a default build; everything else is opt-in and vendored.
- **Go-style coroutines in C++23.** `Task` / `Channel` / `Select` / `ErrGroup` / `WaitGroup` / `UVPP_GO` / `UVPP_DEFER` turn callback code into sequential code; a `Stream` / `Client` / `Server` / `Session` shape is shared by six transports (datagram UDP is the only one without a `Session`), and results come back as `uvpp::Result<T>`.
- **No exceptions, no hidden machinery.** `-fno-exceptions` / `/EHs-c-` is the default and enforced in CI; there is one loop per thread, no hidden thread pool, and every optional feature sits behind an explicit CMake switch.

## Quick start

```bash
git clone --recursive <repo> && cd uvpp   # libuv, zlib-ng, OpenSSL, QUIC, PostgreSQL, Protobuf and simdjson are submodules; SQLite/SQLCipher/KCP are in-tree
cmake --preset linux-x64
cmake --build --preset linux-x64
ctest --test-dir build/linux-x64
```

A TCP echo server is the whole coroutine story — accept, read, write, defer:

```cpp
#include <cstdio>
#include <memory>
#include <utility>

#include <uvpp/uvpp.h>

uvpp::Task<uvpp::Result<void>> Echo(std::shared_ptr<uvpp::Tcp> conn) {
  UVPP_DEFER(conn->Close());
  for (;;) {
    auto chunk = co_await uvpp::ReadFrom(conn.get());
    if (!chunk) co_return uvpp::Result<void>{};            // peer closed
    UVPP_TRY_VOID(co_await uvpp::WriteTo(conn.get(), *chunk));
  }
}

uvpp::Task<void> Serve(std::shared_ptr<uvpp::Tcp> server) {
  for (;;) {
    auto conn = co_await uvpp::Accept(server.get());
    if (!conn) co_return;
    UVPP_GO(uvpp::Loop::Current(), Echo(std::move(*conn)));
  }
}

int main() {
  auto loop = uvpp::Loop::Create();
  auto server = uvpp::Tcp::Create(loop.get());
  server->Bind(uvpp::Endpoint::LoopbackIpv4(0));
  server->Listen(128);
  std::printf("echo on %s\n", server->Local().ToString().c_str());
  UVPP_GO(loop.get(), Serve(server));
  loop->Run();
}
```

That is a trimmed [`examples/core/coro_echo.cc`](examples/core/coro_echo.cc); **58 runnable examples** live under `examples/`, and CMake integration (FetchContent / `find_package` / `add_subdirectory`), threading rules and the per-module API are in [`docs/API-REFERENCE.md`](docs/API-REFERENCE.md).

## Measured performance

One 2-vCPU VM, single core each, loopback, server on cpu0 and client on cpu1 (`taskset`), alternating pairs **inside one window**, medians. CPU is the server process's own `user`+`sys` from `/proc`, divided by completed requests.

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

- Every row is the **median of alternating pairs inside one window** — uvpp and the baseline interleaved, so both arms see the same host conditions; **numbers from different windows are not comparable** (this VM drifted by more than 2x within one day on the same binary), so only side-by-side ratios are quoted. The full method — including the batched WebSocket client that used to cap throughput and the HTTP pair harness that verifies body fidelity before every pair — is in [`docs/BENCH-E2E.md`](docs/BENCH-E2E.md).
- The baseline's document root must sit on **tmpfs**: on overlayfs the same server reports 1,390 QPS instead of 80,406 because every request pays `stat`+`open`+`read`+`close`. The two plaintext WebSocket rows are the only level ones (105% and 109%), and the gap is in user space, not syscalls: uvpp's `sys` is lower (1.12 vs 1.19 on WS, 2.28 vs 2.97 on WSS) while the frame layer and echo loop cost +0.15 µs (WS) and +1.31 µs (WSS) of `user` per message.
- HTTP wins are led by `sys`: **3.3–4.3 µs/request versus 6.6–7.1 µs**, from coalescing writes so one `write` covers many responses; `user` is also lower in all four HTTP/HTTPS cells (2.62 vs 3.16 plain, 8.00 vs 8.28 gzip, 5.59 vs 5.88 HTTPS, 10.66 vs 11.25 HTTPS+gzip).
- Compression wins are semantic rather than accidental: with `no_context_takeover` (what browsers request, and uvpp's default) every message needs a clean zlib window; uvpp honours that, the baseline keeps the sliding window instead, which is cheaper and not what the client asked for. Part of the margin is the compressor — 8.97 µs/message against zlib-ng versus 14.7 µs against zlib 1.2.11, which is what the baseline links. A second window the same evening put the compressed rows at **1.8–2.4x** and the plaintext rows at 101%–103%; rebuilding an older commit reproduces that shift, so it is host state, not a code regression — read the compressed rows as a range.
- io_uring was measured and rejected (1.23x peak, 0.95x median on sockets). Going past these numbers means changing the premise: more cores (`LoopPool` + `UV_TCP_REUSEPORT` — on WS echo two workers moved 446k -> 509k QPS with CPU per message flat at 1.80 -> 1.98 µs and a 53/47 worker split), not more micro-optimisation.
- Beyond the eight scenarios, measured in an earlier window: raw TCP echo 64 B round trip **220,517 QPS** against a hand-written epoll reference (about 200 lines of C) at 134,375 QPS, **164%**. Method and raw per-round data: [`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md).

## Main modules

Every module has its own umbrella header (`<uvpp/core.h>`, `<uvpp/web.h>`, ...); include only the modules you need, or `<uvpp/uvpp.h>` for the full stack. Optional modules are gated by build flags (see [Requirements and platforms](#requirements-and-platforms)) and never pull new dependencies into the core.

| Header | Module | What it provides |
| --- | --- | --- |
| `core` | Coroutine runtime & primitives | `Task`/`Channel`/`Select`/`ErrGroup`/`WaitGroup`/`UVPP_GO`, `Loop`/`LoopThread`/`LoopPool`, timers and two monotonic clocks, bounded caches (LRU/FIFO/LFU/SLRU), buffers, codecs, TLV, `Stream` base, `Hash`, metadata store interface |
| `platform` | OS & filesystem adapters | Async `Fs`/`File`, `Process` spawn, `Resolver` and `DnsCache`, network interfaces, OS facts, CSPRNG (`Random`), socket options, URL helpers |
| `transport` | Transports & connection engine | Unified stream/datagram facades for TCP, UDP, Unix/Windows pipes, KCP (64-bit conv, migration, auth), TLS (`UVPP_TLS`), DTLS 1.2 (`UVPP_DTLS`); retry/racing dialer, transport manager/router, QoS, path MTU, metrics, `SO_REUSEPORT` scaling |
| `web` | HTTP/1.1 & WebSocket | HTTP client/server, `http::Service` routing, static/Range/ETag/304 content (`ServeContent`), connection pool; WebSocket client/server with optional `permessage-deflate`; gzip and deflate need `UVPP_FILTER_ZLIB=ON`; no HTTP/2 or HTTP/3 |
| `p2p` | NAT traversal & P2P data path | ICE (RFC 8445), STUN client and multi-worker `stun::Service` (RFC 5780), TURN client, NAT-PMP/PCP/UPnP, IPv6 SSDP/IGDv2 pinholes; P2P mux/transport/negotiation, X25519+HKDF-SHA256 key schedule and AES-256-GCM KCP auth, shared UDP socket with 2-byte protocol prefix and the optional ngtcp2 backend |
| `signaling` | Signaling & access control plane | Channel/session with seq/ack continuation and offline queue; router, discovery, cluster, policy, query, WSS gateway, catalog sync; access connection layer (`AccessServer` aggregating TLS/TCP and WSS listeners on one loop plus externally handed streams, `AccessConnection`, `SendQueue` with backpressure, `LocalConnectionTable`, rate limits) and session layer (`AccessSessionService`: Handshake → Register → Heartbeat, `session_token` stored as SHA-256 with constant-time check, idempotent register, pluggable peer auth); `EndpointList` scheduling (region/ISP groups, monotonic version, HMAC-SHA256 signature, weighted selection, `ConfigPush`); `RaceClient` (two-stage race ranked by `t1+t2`, champion-only register, ordered fallback, circuit breaker, good-horse probe) |
| `pcdn` | PCDN data plane | Block/piece/resource catalog and `file_id`, cache source, scheduler, node server, deploy task/dispatcher, transfer/download, heat aggregation |
| `config` | Configuration center | `config::` entries with namespaces/versions; in-memory and PostgreSQL authority plus optional Redis cache projection |
| `registry` | Service registry & leases | In-memory/Redis registry, node info (`isp`, `weight`, `transport_mask`, `list_version`), `LeaseManager` heartbeat/registration/deregistration, discovery events and `EndpointList` inputs |
| `proto` | Shared control-plane schema | Single `proto/uvpp/v1` schema tree and envelope/registry codec shared by PCDN and signaling backends (built with `UVPP_PROTOBUF=ON`) |
| `store` | Database client plugins | Optional Redis RESP2 client and PostgreSQL libpq pool/transactions/timeouts; core `MetadataStore` (`Memory`/SQLite/SQLCipher) lives in `core/store.h` |
| `resilience` | Resilience & quality controls | Token-bucket rate limiting, circuit breaker, FEC, bandwidth estimator, link quality/probes, traffic tap/throttle |
| `observability` | Metrics, tracing & logging | Prometheus-compatible metric registry/sinks, trace/span context propagation, structured crash-safe logger with flat `module.process.date.seq.log` routing (detailed below) |
| `integrations` | External service clients | Optional (`UVPP_INTEGRATIONS=ON`) S3 (SigV4), Consul, Elasticsearch, Prometheus remote-write; JSON scanner, Snappy and protobuf wire helpers |
| `rpc` | Lightweight RPC | Optional (`UVPP_RPC=ON`) request/response + notification RPC over any uvpp `Stream`, sharing the same loop and error model |

### Logging (`observability/log.h`)

`uvpp::log` is a structured, crash-safe logger built into the same library, with no extra runtime dependency:

- **Structured records and context**: `Record` carries level, timestamp, thread/process identity, source location, trace/span/request/node fields and structured key-values; `Field(...)`, `ContextScope` and `ScopedField` make structured logs one line, and every record can be rendered as text or NDJSON/OTel JSON; the JSON formatter also takes a `lean` switch that drops the per-process constants `pid`/`tid`/`process`/`logger`, which cuts about a quarter of the bytes per record and 27% off JSON write time in the 200k×32B benchmark; a `minimal` preset goes further (drops `service`/`env`/`host`, caller location, `severity_number`, empty `attributes` and the duplicate copies of outer fields inside `attributes`), taking JSON writes from 149.1 ms to 50.1 ms on a full-context record.
- **Chinese and ASCII escape at batch speed**: the JSON escaper splits into two batch paths — `AppendJsonUtf8Run` still validates every code point exactly as before (truncated sequences, overlong forms, surrogates and `> 0x10FFFF` all still become U+FFFD) but writes a whole run of valid code points in one append, while `AppendJsonAsciiRun` keeps the original 8-byte block skip; on a render-only benchmark a 1 KB Chinese message goes from 4816 to 1656 ns per record (-65.6%), a 33-byte Chinese message from 124.7 to 90.1 ns (-27.8%), and 1 KB of pure ASCII also improves from 254 to 243 ns (-4.5%). A message that mixes Chinese and ASCII -- the normal shape of a real log line -- is handled by one batched pass instead of one re-entry per switch, which takes a real-shaped record from 397 to 299 ns of render (-24.7%) and the end-to-end Chinese scenario from 125.4 to 99.4 ms per 200k records (-20.7%, and -36.9% against 157.5 ms in 7.15.1); byte-for-byte equivalence is checked by same-process differential fuzzing over 40023 inputs (0 mismatch).
- **Stable field runs render once**: `span_id`, `parent_span_id`, `request_id`, `node_id`, `service`, `env` and `host` are printed on every record yet stay byte-identical along one call chain, so the whole rendered run is cached per thread and a hit costs a single `append`; a hit requires the same formatter, the same `include_empty`/`drop_deployment` flags, matching pointers and lengths per field and an equal `memcmp` of the contents (so a reused buffer holding new bytes is never mistaken for the old one), while four consecutive misses put the cache on a 4096-record bypass so a scenario that changes `request_id` on every record pays nothing extra; render-only 5-field context goes from 327.0 to 255.5 ns per record (-21.9%), and direct JSON rendering of 200k records goes from 52.5 to 39.0 ms for ASCII and 86.9 to 75.6 ms for Chinese (-25.6% / -13.0%). End to end through the real `FileSink` the cost is dominated by file rotation and mmap dirty-page throttling, where no stable gain could be measured, so no end-to-end claim is made here.
- **UTF-8 code-point specialisation for CJK escaping**: `message` rendering takes about 78% of a 470 B JSON record and, for a Chinese run, every code point used to compute `min_cp` and run a range plus a surrogate check; there is now a **3-byte code point** fast path that only tests for truncation, two continuation bytes and the two real edges (`E0`/`ED`), so `E1..EF` followed by two continuation bytes returns legal at once (every byte of a legal multi-byte sequence is ≥ 0x80, so it can never collide with `"`, `\\` or a control byte — once it is legal it is copied verbatim), while the 2-byte and 4-byte branches are untouched; 200k Chinese records go from 73.3 to 61.3 ms (**-16.4%**) for render-only and from 107.2 to 97.2 ms (**-9.3%**) end to end through the real `FileSink`, the pure-ASCII case is unchanged, and a 306-line golden run (including 15 UTF-8 edge cases: overlong encodings, surrogates, out-of-range, truncation, lone bytes) stays byte-identical.
- **Rotation stops rebuilding path objects**: every shard rotation built two paths (the shard name and the WAL name) through `std::filesystem::path` plus `std::to_string`, which alone cost more than ten microseconds; the implementation now pre-composes three prefixes and rotation only does `append` plus `std::to_chars`, cutting a shard open from 21 µs to 6 µs. A WAL window reset no longer memsets the whole 64 KiB buffer (1642 times per 200k records) either: crash recovery trusts the `valid_end` already published in the WAL header and still trims a torn trailing line with `LastNewlineEnd`. End to end through the real `FileSink`, 200k Chinese records go from 98.1 to 95.0 ms (**-3.2%**, 6 of 6 pairs faster) and the ASCII case from 59.6 to 57.6 ms (**-3.4%**, 5 of 6).
- **Performance regressions are now caught by a gate instead of by a human reading a table**: `uvpp_bench_log --gate` runs five fixed scenarios (render vs end-to-end, ASCII vs UTF-8, plus the text template) and judges the dimensionless ratio *best-round time / calibration time*, where the calibration is a logger-free fixed-work loop so frequency and neighbour noise cancels in the quotient; budgets are keyed by machine class (`benchmarks/log_budgets.tsv`) and an unknown machine prints its numbers and passes, which is how a new host seeds its first row. Judging medians used to misfire one run in three (`real_json` +5.7%); the ratio on the best round passed six runs in a row, and lowering a budget on purpose makes it report `REGRESSED +10.4%` as it should (see `docs/LOG-PERF-GATE.md` for usage and limits).
- **"We never drop a line" is now two readable gauges instead of a promise**: `FileSink::Stats` gained `pending_bytes` (bytes accepted into the WAL window but not yet inside the final `.log`; it hugging `file_bytes` means production has caught up with the disk and the next write pays a synchronous flush plus rotation — latency, never loss) and `overlong_records` (the one subset of `failed` that a config change fixes: the formatted line did not fit `max_record_bytes` or exceeded one shard's `file_bytes`). `dropped` stays 0 because there is no drop branch to take, and the new tests assert that alongside the watermark going back to 0 after `Flush()` (see `docs/LOG-BACKPRESSURE.md`).
- **A cross-platform matrix that keeps itself honest, and one real gap it found**: auditing the log module's platform branches turned up a false equivalence — `sync_flush` called only `FlushViewOfFile` on Windows, which MS documents as insufficient to reach the device unless followed by `FlushFileBuffers`, so the "survives power loss" promise did not hold there. Both flushes now go through two helpers (`SyncFdToDisk` / `SyncMapRegionToDisk`) and the module has no bare `fsync`/`FlushViewOfFile` call sites left. The ten axes are tabulated per platform in `docs/LOG-PLATFORM-MATRIX.md`, including the one difference deliberately not fixed (gzip leaves a truncated `.gz` on POSIX versus a `.tmp` on Windows), and `scripts/ci/check_log_platform_matrix.sh` fails CI whenever a source file gains a platform macro the table does not register.
- **The last item on the architect's list was measured and dropped instead of built**: pointerizing `Record`'s upper-context fields (272 B → 136 B) would have been a MAJOR ABI break, so it was sized first with an ABI-neutral stand-in (a thread-local `Record` whose cold fields initialise once). The synthetic bound looked like 13.2 ns per record (~10% of `fmt_json`), but the real A/B went the other way: 20.09 ms → 21.02 ms median, 4.6% slower, because those 272 B already live in one hot stack/L1 line and the compiler folds the default-init-and-overwrite into a few aligned stores. Dropped, and recorded with both numbers in `docs/LOG-BENCHMARK.md` so nobody retries it.
- **No half-written archive survives `Flush`/`Close` any more**: asynchronous compression writes `<archive>.part.<pid>.<n>` first and renames it afterwards, but `Flush`/`Close` only cancelled in-flight tasks and never waited for the executor thread to drop its temp file, so a directory listing right after they returned could still show a `.part` file; `DrainCompressionLocked` now waits for the executor's `compress_executor_busy` to clear before taking the queue over, so the directory only holds `.log` and `.log.zip` once `Flush` returns (new regression test `log_route.async_compression_leaves_no_part_file_after_flush`).
- **Single-copy persistence now has its fast path**: in `zero_copy` mode `FastFileFormatAt` used to `return kFastFallback` for anything that was not message-only, so every record fell back to the generic path (the old +425% measured that fallback, not the idea); mapped mode now formats straight into `map + pos`, touches no WAL header and does no second `pwrite`, taking that mode from 386.9 to 329.9 ms over 200k records (**-14.7%**). It is **still 3.7 times slower than the WAL** (90.2 ms) though: `ru_minflt` goes from 712 to 21 681 at roughly 5 µs per user-space fault on this machine, and a mapped rotation costs 438 µs versus 6 µs on the WAL path, so single copy trades a batched 16 µs kernel memcpy per 64 KiB for a 5 µs page fault per page; the WAL therefore stays the default and `zero_copy` is only for cases that need the final file visible immediately.
- **`attributes` no longer duplicates outer fields**: with `attributes_dedup` on by default (`JsonFormatterOptions::attributes_dedup` and `FileSink::Options::json_attributes_dedup`), the JSON formatter stops writing `tag`/`process`/`logger`/`service`/`env`/`host`/`request_id`/`node_id` a second time inside `attributes`, which now carries only caller-supplied structured fields; measured on the render-only path that is 340.5 → 169.8 ns per record (-50%), and 80.1 → 62.0 ms for JSON writes in the 200k×32B benchmark (-22.6%). Setting either switch to `false` restores the old shape. What remains is a fixed ~21 ns per string field, so merging the writer's `append` calls for those fields measured +4.3% and skipping the escape scan measured -1.8% (inside noise) — both were reverted and are documented in [`CHANGELOG.md`](CHANGELOG.md) 7.15.1.
- **The default template renders inline**: `{timestamp} [{level}] [{tag}] {message}` — by far the most common template — is now rendered inside the header: one length computation, one capacity check, the timestamp prefix cached per second, level and tag written straight at their offsets, with no cross-TU function-pointer call and no per-segment capacity check; on 200k lines default text goes from 17.16 ms to 13.47 ms (-21.5%) and traced text from 17.42 ms to 13.25 ms (-24%), byte-identical to the generic renderer.
- **Never half a line**: the per-thread WAL reserves space for the length of the previous record and always clamps the render buffer to what is left; if the text formatter hits its soft limit (it truncates on character boundaries), the fast path fails and falls back to the generic path so the sink can rotate, instead of writing a truncated half line.
- **Trace stays on the fast path**: the default text template carries no trace/span slots, so a record with an active trace still formats straight into the WAL whenever the formatter is the default one — no 272-byte `Record` build and no intermediate copy; on 200k lines traced default text goes from 22.3 ms to 16.05 ms (-28%), narrowing its gap to untraced logs from 45% to 6%.
- **Tracing on the hot path**: when a trace context is active (`SpanScope`/`trace::Scope`), the record still reuses a thread-local `Record` and renders span/parent/trace ids into stack buffers instead of allocating a `std::string` per id, so a traced record costs 28.0 ms per 200k lines (+53%) rather than 37.6 ms (+105%) over the untraced baseline.
- **Two sinks, one contract**: `ConsoleSink` writes to platform logs (Android logcat / iOS os_log) or stdio with TTY colors; `FileSink` is the only file sink and owns flat `<module>.<process>.<yyyymmdd>.<seq>.log` files, crash-safe mmap WAL recovery, per module×process quota rotation and asynchronous zip/gzip archiving with zero dropped lines; `MemorySink` and custom `Sink` are drop-in alternatives.
- **Timestamp cost pushed to the floor**: records timestamp themselves from the kernel coarse clock (`CLOCK_REALTIME_COARSE`, measured 5.7 ns/call) instead of `system_clock` (measured 1271 ns/call in a virtualized host without vDSO) — 223× cheaper; on 200k lines the end-to-end default text path drops from 291.1 ms to 22.1 ms (13.2×) and JSON `minimal` from 317.1 ms to 30.5 ms (10.4×). Switch back to the precise clock with `log::SetClockSource(log::ClockSource::kPrecise)` when nanosecond timestamps are required.
- **Context is no longer re-copied per line**: `service`/`env`/`host`/`request_id`/`node_id`/`logger` stay constant inside one request, so the hot path now compares a context version instead of rebuilding six `string_view`s (96 bytes) every line — 200k lines of the end-to-end default text path go from 20.7 ms to 18.5 ms (-10.6%).
- **Multi-threaded writes**: write/failure counters live in per-thread `alignas(64)` slots, so two cores writing the same `Logger` no longer ping-pong one cache line — in the 200k-line benchmark the logger layer goes from 8.9 ms to 6.2–7.5 ms on two threads (with the old counters two threads were slower than one).
- **Ergonomic call styles**: `UVPP_LOG_*` accepts structured fields, `UVPP_LOGF_*` does compile-time checked printf formatting with lazy arguments, `UVPP_LOG_STREAM_*` offers `<<` syntax, `UVPP_LOG_ONCE_*` and `UVPP_LOG_EVERY_N_*` throttle noisy loops, and `UVPP_LOG_COMPILE_LEVEL` strips lower levels at compile time; `Logger::Enabled()` / `Flush()` and `log::Flush()` cover guards and shutdown.
- **Multi-process routing**: use a stable process name (`main`, `worker`, ...) rather than PID; `RouterSink` / `SetupProcessLogger` route by process × module prefix into the same flat directory with `{process}`/`{date}` templates, preserving filename stability across restarts.
- **Every cell measured, and the weak cell said out loud**: with the four cells in `benchmarks/log_compare.cc` (same process, paired, 5 rounds, all writers checked to be writing the same bytes), uvpp is ahead end to end everywhere — `file` 3.4–3.9× over spdlog and 2.3–3.0× over quill, `flush_each` 34×, `console` 10.3–11.5× / 6.3–6.6×, `quota_gzip` 2.4–2.9× / 2.2–2.6× — while the doc spells out the three places the cells are not strictly comparable (per-record flush reaches the page cache on both sides, quill has no per-record durable mode, and rotation is not quota+compression); the byte self-check also caught spdlog's async logger dropping 12% and 93% of records in two cells, which is why no async number appears without it ([`docs/LOG-BENCHMARK.md`](docs/LOG-BENCHMARK.md)).
- **Measured against the top loggers, not adjectives**: `benchmarks/log_compare.cc` runs the same cell — 200k records of 32 B, messages only, no rotation, all three writing 6 600 000 B as a self-check — against spdlog 1.17 and quill v15, and prints the write loop and the closing flush as separate columns: an async logger that memcpys into a growing queue shows 14 ns/record in the loop and then 6.0–11.6 ms of flush, so end to end uvpp takes 6.0–6.6 ms against quill's 11.2–17.0 ms and spdlog's 30.5–32.4 ms — 4.8–5.4× over spdlog but **only 1.7–2.8× over quill**, and the table is honest about that ([`docs/LOG-BENCHMARK.md`](docs/LOG-BENCHMARK.md)).
- **Two processes can share one directory**: the same `module`+`process` written by two processes used to `O_TRUNC` each other's shard — the shard counter was per process, the hidden WAL name was the slot address (unique only inside one process), and the startup scan adopted the peer's live file as closed, so rotation resumed it and the quota even compressed it away; shards are now claimed with `O_CREAT|O_EXCL` and retried on collision, the WAL name carries the pid, and an adopted file is `mtime`-gated so a peer's live file is never resumed, compressed or deleted — two processes × 400 lines now land in two shards with all 800 lines intact (`log_route.two_processes_same_module_never_lose_or_corrupt_lines`), and `quota_bytes` is documented as per sink instance rather than per module×process.
- **Claims come with a way to check them**: `uvpp_bench_log --soak-seconds=14400` runs rotation, quota cleanup, async compression, background flush and four writer threads at once and fails on any contract breach (`dropped==0`, `pending_bytes==0` after `Close`, `compress_failed==0`, no `.part.`/`.tmp` residue) — 90 seconds of it write 177 000 000 lines at 2.1 M lines/s with 245 155 rotations, zero drops and a flat 7 MB RSS; the log formatters also have a libFuzzer target (`-DUVPP_BUILD_FUZZERS=ON`) and the CI runs the log suites under ASan+UBSan, with a nightly job doing the four-hour soak plus the whole suite sanitized ([`docs/LOG-PRODUCTION-READINESS.md`](docs/LOG-PRODUCTION-READINESS.md)).
- **Six cells on one bench: five ahead, one recorded honestly as a tie**: `benchmarks/log_compare.cc` now covers `file` / `file_2t` (two threads sharing one sink) / `flush_each` / `console` / `quota_gzip` / `json`, paired in-process, best of 5 rounds, with hard byte self-checks on disk (`file`/`file_2t`/`flush_each` must land exactly 6 600 000 B, `json` is checked on 200k records). 7.24.8 numbers: `file` 3.4–3.9× (vs spdlog) / 2.3–3.0× (vs quill), `file_2t` 4.6× / 3.8–4.3×, `flush_each` 34×, `console` 10.3–11.5× / 6.3–6.6×, `quota_gzip` 2.4–2.9× / 2.2–2.6×; `json` is 2.1–2.2× vs spdlog but **0.8–1.1× vs quill, a tie** — that cell is write-bandwidth bound (0.65–0.87 GB/s), our minimal schema is 28 B longer per record while formatting costs only 38 ns more, and the two ways out (`FormatDefaultFast`, dropping those 28 B) are documented but each costs something, so the tie is not sold as a win.
- **`minimal` now cuts its keys down to single letters**: `JsonFormatterOptions::short_keys` (implied by `minimal`) squeezes `timestamp`/`level`/`tag`/`message`/`attributes` into `t`/`l`/`g`/`m`/`a`, switches the timestamp to ISO 8601 basic (`20270102T030405.678Z`) and writes the level as one letter, while optional fields (`trace_id`/`request_id`/`error`, …) keep their readable names for debugging. Same-binary A/B (one Formatter, one 64 KiB batch, 5 alternating rounds): short keys 10.89–12.33 ms / 90 B, long keys 13.87–14.33 ms / 122 B — **1.24× faster, -26% per record**; the `json` cell of the six-cell bench therefore drops from 24 400 000 B to 18 800 000 B, exactly quill's byte count. Key names are a contract; the mapping table is in the API reference and the module README.
- **Sanitizer evidence moved from "wired into CI" to "actually ran here"**: ASan + UBSan builds the whole tree at `-O0` (`RelWithDebInfo` gets `cc1plus` OOM-killed), `log_route` 28/28 and `log_template` 17/17 emit 0 `ERROR:` lines, and the run caught 3 lifetime defects in test code (`MemorySink::records()` returns a snapshot copy, `Record::message` is a `string_view`), now fixed; a gcc fuzz harness over 200k inputs found 0 crashes. The authoritative description of interfaces, option defaults and runtime contracts now lives in a [module README](src/observability/README.md).
- **Same fast path with context**: a record carrying `LogContext`/`ContextScope` (service, env, host, request/node id) reuses the thread-local `Record` and, for the default text template, the lock-free file entry — also while a trace is active, since that template has no trace slots; JSON records deliberately stay on the generic `FileSink::Write` because measurement shows it is faster for large records.
- **The logger now has real call sites, not just benchmarks**: three low-frequency entries log through it — `signaling.conn` at debug for every connection accepted/closed (`server.connection.id`, `network.transport`, live connection count), `signaling.register` at info for first and idempotent registers (`peer.id`, `session.id`, `endpoint.count`, `endpoint.version`, `register.replay`), and `pcdn.dispatch` at info for every deploy task (`task.id`, `pcdn.node`, `pcdn.pushed`, `pcdn.priority`, `pcdn.state`). Every call site short-circuits on `Enabled(level, tag)` before building fields, and field names follow OpenTelemetry spelling where one exists, so a collector needs no translation layer. Three existing unit tests now assert the lines: connection lifecycle end to end, exactly one register line with matching endpoint count/version, and the dispatch line carrying its task id.
- **Re-measured cell by cell, with the two weak cells left standing**: the six cells were re-run on 7.24.9 after the key diet, two full rounds each, best round per library, ratios taken against the best of both competitors. The numbers had to be taken behind a `CLOCK_REALTIME → CLOCK_REALTIME_COARSE` preload shim, because this host traps the fine clock to the hypervisor at 4 151–13 118 ns per call and both competitors read it once per record, which alone added 0.8–2.6 s to a 200k-record cell (`CLOCK_MONOTONIC` is left alone so the harness keeps its own timing). Under that shim: `file` **2.52×** over spdlog and 1.43× over quill, `file_2t` **4.35× / 4.15×**, `flush_each` **31.2×**, `console` **17.2× / 6.7×**, `quota_gzip` **2.08× / 1.02×**, `json` **1.6–1.9× over spdlog but undecidable against quill** — that last cell writes the identical 18 800 000 B per round on both sides (counted at the `write`/`pwrite` boundary), and after five repeats we land at 45.6–51.9 ms (±7%) against quill's 27.9–55.5 ms (±33%), while an independent probe puts plain `pwrite` of the same bytes at 37.7–48.0 ms and our WAL mmap dirtying at 0.75–0.90 ms, i.e. we are at the floor plus about 8 ms of formatting, and quill's best run sits below that same floor · so the cell is reported as undecidable on this host, neither a win nor a loss ([`docs/LOG-BENCHMARK.md`](docs/LOG-BENCHMARK.md)).
- **Fast path without giving up safety**: lock-free per-thread WAL cursors, message-only direct formatting, cached process identity and background flush/compression; in the 200k×32B benchmark on a 2-vCPU VM a single-thread message-only file write takes about 3.5–4.7 ms and gzip rotation about 5–7 ms — head-to-head numbers against the top C++ logging libraries are in [`docs/LOG-BENCHMARK.md`](docs/LOG-BENCHMARK.md).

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

## QUIC: the P2P data path, and which stack to pick

QUIC lives only on the P2P data path (`p2p`, `QuicBackend`): it shares one raw UDP socket with STUN and KCP, so a 2-byte prefix is inserted before every QUIC payload — byte 0 is a magic that keeps it from colliding with STUN's standard header, byte 1 is the protocol type used to route the payload (KCP, QUIC, ...). The stack never sees the prefix: the socket owner adds it on send and strips it before `FeedDatagram()`. Signaling and every other transport run over TCP/TLS-TCP/UDP/KCP/pipe/WebSocket (browsers join through the WSS gateway); the msquic-based `quic::Client` / `quic::Server` / `quic::Session` transport has been removed.

One QUIC backend sits behind `QuicBackend` for the P2P role: ngtcp2. It owns no socket (off by default, build flag `UVPP_NGTCP2`), and its shape is inbound via `FeedDatagram()`, outbound via the `Attach().send` callback ([`docs/QUIC-SHARED-SOCKET.md`](docs/QUIC-SHARED-SOCKET.md)). Its sources are git submodules (`third_party/picotls`, `third_party/ngtcp2`): after `git submodule update --init --recursive` CMake builds them in tree. It runs TLS through picotls on OpenSSL 3, the library `UVPP_TLS` already links — one TLS stack, one libcrypto, no BoringSSL. picoquic used to sit beside it and was removed in v7.24.11 ([`docs/PLAN-SIGNALING.md`](docs/PLAN-SIGNALING.md) 14.8); the numbers below are kept as the measurement that decided it.

### Which stack to pick

`uvpp_bench_quic_backends` (built with `UVPP_BUILD_BENCHMARKS=ON` and `UVPP_NGTCP2=ON`) puts the engine in one process with **no socket in the loop**: each side's `send` queues the datagram, and the next round feeds it to the peer through `FeedDatagram()`. What it measures is the adapter plus the QUIC stack's own CPU cost — TLS 1.3 record layer, framing, ACKs, stream bookkeeping — and nothing else. It is not a network benchmark.

Method: 16 MiB one-way stream, 16 KiB chunks, 2-vCPU VM, 5 rounds alternating A B A B (background load on this box drifts 2–3x over a minute, so a block-per-backend order would compare different machines); the best round per backend is shown.

| Backend | Throughput | CPU per MiB | Relative CPU | 16 MiB datagrams | wire/pay | Active path migration |
| --- | --- | --- | --- | --- | --- | --- |
| **ngtcp2** | **125.8 MiB/s** | **7.7 ms** | **1.00x** | 16 012 | 1.045 | yes |
| picoquic (removed in v7.24.11) | 62.6 MiB/s | 13.4 ms | 1.74x | 14 941 | 1.032 | yes |

**Verdict: ngtcp2, and it is now the only one.** Read the ratios, not the absolute numbers: absolute values move with the host's background load, while the ordering and the ~1.7x CPU gap held across repeated alternating runs — which is why picoquic was removed rather than kept as a second switch. ngtcp2's numbers use `Ngtcp2Options::ack_thresh = 16`: with ngtcp2's default 2, the same day's A/B measured 87.6 MiB/s, 11.2 ms/MiB, 22 442 datagrams and wire/pay 1.070, because one standalone ACK datagram is sent per couple of data packets. A third stack, xquic, was measured the same way at 3.60x ngtcp2's CPU (9.9 MiB/s, 100.0 ms, no proactive path migration) and has been removed from the tree; the bench also found and fixed two real bugs (ngtcp2 never returned flow-control credit, xquic stranded data queued past one window), see section 8 of [`docs/QUIC-SHARED-SOCKET.md`](docs/QUIC-SHARED-SOCKET.md).

## How it differs from other libraries

In one line: **a C++23 coroutine network stack on top of libuv**, not "yet another RAII wrapper". Beyond TCP/UDP/pipe/KCP/HTTP/WS it ships ICE/STUN/TURN traversal, a signaling control plane and a PCDN block cache — three things the C++ ecosystem has no drop-in replacement for. The mental model is Go's: `net.Dialer` maps to `Dialer`, `pion` to `ice::Agent`, `http.Server` to `http::Server`.

| What you might use instead | What it is good at | How uvpp differs |
| --- | --- | --- |
| **uvw** | RAII wrappers for libuv, header-only, C++17 | uvpp adds coroutines (`Task`/`Channel`/`WaitGroup`/`UVPP_GO`), a uniform `Client`/`Server`/`Session` facade across six transports, HTTP/WS/KCP, ICE and signaling |
| **Boost.Asio (+ Beast)** | Mature reactor, executors and ecosystem; HTTP/WS via Beast | No template-expansion tax; one error model only (`int` error codes + `Result<T>`, no exceptions anywhere, enforced in CI); KCP and NAT traversal built in, which Asio makes you assemble yourself |
| **Drogon / Pistache** | Batteries-included HTTP frameworks (routing, ORM, templates, AOP) | uvpp is transport and protocol only, no ORM or templates; in exchange it gives you pipe/KCP/UDP/WS and NAT traversal, which Drogon does not |
| **libjuice / libnice + coturn** | ICE, TURN, plain C | uvpp includes ICE (RFC 8445), RFC 5780 mapping/filtering behavior discovery, a multi-worker STUN service, IPv6 SSDP discovery with IGDv2 pinholes, NAT-PMP/PCP and a TURN client, sharing one coroutine layer and one error model with signaling and transports |
| **brpc / gRPC** | Rich RPC frameworks with IDL, streaming and code generation | uvpp ships a small request/response + notification RPC that runs over any `Stream` (TCP, KCP, TLS, pipe) with no protobuf or HTTP/2 machinery — enough for internal control channels, and it shares the loop with the data path |
| **Assembled from libraries** | Prometheus client, S3 SDK, Consul client, log library, each with its own loop and thread pool | uvpp's `observability` and `integrations` modules are the same coroutine stack: metrics with a scrape endpoint, tracing, structured/MMAP logs, S3 (SigV4), Consul, Elasticsearch and Prometheus remote-write, all on the loop you already run |
| **Seastar** | Share-nothing maximum throughput | uvpp uses a libuv loop + `LoopPool` (one `SO_REUSEPORT` listener per worker), runs on Windows/macOS/iOS/Android, and needs no kernel tuning |
| **nginx / raw epoll** | Mature, stable, dependency-free HTTP server and event loop | uvpp is **158%** of nginx on single-core HTTP at **0.60x** the CPU, and **164%** of a hand-written epoll reference on raw echo (previous section) — and the same codebase can add WebSocket, a custom binary protocol and NAT traversal |

**Do not use uvpp if**:

- you only need an HTTP server — a batteries-included framework (see the table above) has a wider feature surface, or just use a standalone server;
- you need HTTP/2 or HTTP/3 — only HTTP/1.1 and WebSocket are here (QUIC itself was evaluated and measured in [`docs/QUIC-EVAL.md`](docs/QUIC-EVAL.md), and the P2P data plane has one QUIC backend, ngtcp2, sharing the one UDP socket, off by default);
- your toolchain is stuck on C++17 — without coroutines uvpp's main value is gone, use a C++17 libuv wrapper instead;
- you need multi-core linear scaling of throughput — one core is already at the ceiling ([`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md)); go further with `LoopPool` + `SO_REUSEPORT` across processes, or move to an io_uring-based runtime;
- you need 100k connections on Windows — supported, but only Linux x86_64 has been load-tested ([`docs/HTTP-WS-TLS-AUDIT-FINAL.md`](docs/HTTP-WS-TLS-AUDIT-FINAL.md)).

## Where it fits

- **Long-connection gateways / front ends**: HTTP/1.1, WebSocket and your own binary protocol on one loop, with a `Session`/`GracefulStop` shell to wind down.
- **P2P and NAT traversal**: ICE (RFC 8445), STUN behavior discovery (RFC 5780), a TURN client, NAT-PMP / PCP, IPv4 **and** IPv6 SSDP discovery (the firewall ST over `ff02::c`, IGDv2 `AddPinhole` / renewal / release) — no third-party ICE/TURN assembly required.
- **More than one core**: `LoopPool` + `UV_TCP_REUSEPORT` puts one listener per worker on the same port; `examples/web/pooled_ws_server.cc` is the echo server from the benchmarks with those two lines added (`--workers N`). `examples/web/pooled_http_server.cc` is the HTTP one, and `uvpp_bench_io_path --mode server|ws-echo --workers N` brings the same shape to the benchmarks; two HTTP workers keep the per-request CPU at about 0.6x the baseline's ([`docs/BENCH-E2E.md`](docs/BENCH-E2E.md)).
- **Signaling control plane**: `AccessServer` aggregates TLS/TCP and WSS listeners on one loop and accepts streams handed in from any other transport; `AccessSessionService` runs the Handshake → Register → Heartbeat path with renewable session tokens and pluggable peer auth; `EndpointListPublisher` versions and signs access-point lists for `ConfigPush`; `RaceClient` races candidates by `t1+t2` with ordered fallback, a circuit breaker and good-horse probes.
- **Service plumbing**: circuit breakers, token-bucket rate limits, bandwidth estimation, FEC, quality probes and traffic shaping live in `resilience`; metrics, tracing and structured logs in `observability`; they all run on the same loop and none of them needs a thread pool.
- **Servers with your own protocol**: `tlv` tagged-field codec, `Codec` framing, filter chains, KCP reliable UDP transport — all behind the same `Stream` abstraction as TCP.
- **Consistent cross-platform**: Windows x86_64, Linux x86_64/aarch64, Android arm64-v8a, macOS arm64, iOS arm64 — one CMake setup.
- **PCDN and catalog sync**: block cache, resource catalog, scheduler, node server and heat aggregation — all implemented in the repo.

## Requirements and platforms

- Language / compilers: **C++23**, GCC ≥ 11, Clang ≥ 16, MSVC ≥ 19.35 (VS 2022 17.5); below that, configure fails with a plain-language error. The default build has no third-party dependency besides libuv; optional features use the submodules listed under [Third-party dependencies](#third-party-dependencies). The library target compiles with `-fno-exceptions` / `/EHs-c-` by default.
- libuv: **v1.53.0** (CMake default, override with `UVPP_LIBUV_TAG`); minimum 1.41.0.
- Platforms: Windows 10 20H2 (19042) / x86_64, Linux kernel ≥ 5.4 / x86_64 and aarch64, Android 11 (API 30) / arm64-v8a, macOS 11 / arm64, iOS 14 / arm64 (details in [`docs/SUPPORTED_PLATFORMS.md`](docs/SUPPORTED_PLATFORMS.md)).
- Build flags, on by default: tests and examples (host builds), DNS, FS, FEC, KCP (64-bit conv and migration), P2P negotiation / UDP / KCP / protobuf wire, HTTP and WebSocket, registry, config, metadata store (memory), transport manager and metrics. The full switch table - every option, its macro, its default and what it turns on - is generated into [`docs/OPTIONS.md`](docs/OPTIONS.md).
- Build flags, off by default — turn on as needed: `UVPP_TLS`, `UVPP_DTLS`, `UVPP_NGTCP2`, `UVPP_FILTER_ZLIB`, `UVPP_FILTER_CRYPTO`, `UVPP_RPC`, `UVPP_INTEGRATIONS`, `UVPP_PROTOBUF`, `UVPP_REDIS`, `UVPP_POSTGRES`, `UVPP_PLUGIN_STORE_SQLITE` / `UVPP_PLUGIN_STORE_SQLCIPHER`, `UVPP_PCDN_NODE_CACHE`, `UVPP_P2P_MULTI_SOCKET`, `UVPP_P2P_RELAY`, `UVPP_DISCOVERY` / `UVPP_TAP` / `UVPP_SIGNAL_CHANNEL`, `UVPP_BUILD_BENCHMARKS`. Library type and dependency linkage follow the CMake standard `BUILD_SHARED_LIBS` and `UVPP_LINK_DEPS_SHARED`.
- CMake presets: `linux-x64`, `linux-aarch64`, `windows-msvc`, `macos-arm64`, `android-arm64`, `ios-arm64`.

## Third-party dependencies

Everything is vendored under `third_party/` as git submodules pinned at fixed commits (`git clone --recursive` is the whole setup), and CMake is the only thing that builds or links it. There is no provider switch left: `-DUVPP_LIBUV_PROVIDER=system`, `-DUVPP_OPENSSL_PROVIDER=system`, `-DUVPP_ZLIB_PROVIDER=system`, `-DUVPP_POSTGRES_PROVIDER=system` or `fetch` is a hard configure error, so a build can neither reach the network nor silently link a host copy of a library.

Two upstream projects ship no CMake build (OpenSSL is `perl Configure` plus a Makefile, PostgreSQL is autoconf plus make). For those, uvpp maintains the CMake front-end itself, in `cmake/third_party/openssl` and `cmake/third_party/postgresql`: the upstream step runs only where it is the tool of record for code generation (OpenSSL's `Configure` layout table, `build_generated` header/asm expansion, PostgreSQL's configure), and every compile and link after that is a CMake target. `cmake/third_party/openssl/gen_cmake.pl` renders `configdata.pm` into an object list instead of re-deriving OpenSSL's build decisions, which is why the library CMake produces is the same one upstream's Makefile would have produced.

| Dependency | Used by | Where it comes from | Build driver |
| --- | --- | --- | --- |
| libuv 1.53.0 | every transport | submodule `third_party/libuv` | CMake |
| zlib-ng | HTTP/WS gzip and deflate (`UVPP_FILTER_ZLIB=ON`), `uvpp::filter` | submodule `third_party/zlib-ng` | CMake |
| OpenSSL 3.6.5 | TLS/DTLS, AEAD filters (`UVPP_FILTER_CRYPTO`), P2P AES-GCM, QUIC crypto, SQLCipher | submodule `third_party/openssl` | `cmake/third_party/openssl` (Configure for code generation only; CMake compiles every object; `enable-ktls` on Linux) |
| ngtcp2 (+ picotls) | P2P QUIC data path | submodules `third_party/ngtcp2`, `third_party/picotls` | CMake |
| PostgreSQL 18 (libpq) | `UVPP_POSTGRES` store client | submodule `third_party/postgresql` | `cmake/third_party/postgresql` (configure for code generation only; needs bison + flex for a Git checkout) |
| Protobuf 21.12 (`libprotobuf-lite` + `protoc`) | `UVPP_PROTOBUF` control-plane layer | submodule `third_party/protobuf` | CMake; cross-compiling takes `UVPP_PROTOC_EXECUTABLE` for a host protoc |
| simdjson 5.6.0 | `UVPP_INTEGRATIONS` (`json_scan` / ES / Consul JSON) | submodule `third_party/simdjson` | single-header `simdjson.cpp` compiled into uvpp |
| SQLite / SQLCipher | metadata store, PCDN block cache | plain source files `third_party/sqlite3`, `third_party/sqlcipher` (official amalgamations) | CMake; conditional compile of exactly one |
| KCP (ikcp) | `UVPP_KCP` | plain source files `third_party/kcp` (uvpp's 64-bit-conv fork, documented patch) | CMake |

SQLite and SQLCipher stay plain source files rather than submodules: they are distributed as single amalgamation snapshots, and both sit behind one `uvpp::store` C++ interface, so the choice between them is a conditional compile, not a dependency resolution.

## Clocks and timers

uvpp exposes two monotonic clocks through `uvpp::clock` (`include/uvpp/core/clock.h`):

| Need | Clock | Example |
| --- | --- | --- |
| Protocol timeouts: KCP/QUIC retransmit, heartbeats, RTT, ICE/P2P probes, rate limits, graceful shutdown | `ClockType::uptime` (default; pauses during device sleep) | `Timer::Start(delay, cb)` / `Loop::RunAfter(delay, cb)` / `clock::uptime_ns()` |
| Business deadlines counted across sleep: session TTL, offline/deploy tasks, cache TTL | `ClockType::continuous` (keeps running during device sleep) | `Timer::Start(delay, cb, ClockType::continuous)` / `Loop::RunAfter(delay, cb, ClockType::continuous)` / `clock::continuous_ns()` |
| Logs and natural-time alignment | Wall clock | `UnixMillis()` / `FormatRfc3339()` |

```cpp
auto timer = uvpp::Timer::Create(loop.get(), {uvpp::ClockType::continuous, false});
timer->Start(std::chrono::minutes(30), []() { /* session expired */ });
auto caps = uvpp::clock::Capabilities();   // backend names + continuous_degraded
```

Clock reads return `Result<Nanos>` with a negative libuv error code on failure (never a fake zero). `continuous` timers are compensated at the start of the next loop iteration after a wake-up: one-shot timers fire once in deadline order, repeating timers coalesce missed periods to the next future period. No background wake-up is promised.

## Documentation map

| Document | Contents |
| --- | --- |
| [`docs/API-REFERENCE.md`](docs/API-REFERENCE.md) | Full API reference: error model, type suffixes and selection, capability table, per-module details and examples |
| [`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md) | Benchmarks: method, per-round numbers, syscall cost, ceiling and remaining headroom |
| [`docs/BENCH-E2E.md`](docs/BENCH-E2E.md) | The eight-scenario end-to-end matrix: workloads, `scripts/bench-regression.sh`, ratio-only baseline, and the traps that invalidate a run |
| [`docs/SCALING.md`](docs/SCALING.md) | One port across cores and processes: the three supported shapes, what is per worker rather than per service, graceful drain, Windows limits, and the gaps left |
| [`docs/ARCH-SIGNALING.md`](docs/ARCH-SIGNALING.md) | Signaling service architecture design: access/signaling split, ownership table, capacity model, migration |
| [`docs/PLAN-SIGNALING.md`](docs/PLAN-SIGNALING.md) | Signaling batches L1–L9: wire protocol, access connection layer, session layer, endpoint-list scheduling, client race, and what comes next |
| [`docs/QUIC-SHARED-SOCKET.md`](docs/QUIC-SHARED-SOCKET.md) | Shared UDP socket layout (magic + protocol byte), QUIC backend adapter contract, bench method and bugs found |
| [`docs/ARCH-PROTOBUF.md`](docs/ARCH-PROTOBUF.md) | Unified control-plane Protobuf layer: schema tree, envelope, dual-read/single-write and rollout status |
| [`docs/LOG-BENCHMARK.md`](docs/LOG-BENCHMARK.md) | Logger head-to-head benchmark and methodology |
| [`docs/PERF-NEXT.md`](docs/PERF-NEXT.md) | Where the remaining plaintext gap is and how it is measured |
| [`docs/DESIGN.md`](docs/DESIGN.md) | Design contracts and trade-offs |
| [`docs/GO-COOKBOOK.md`](docs/GO-COOKBOOK.md) | Using the Go-style coroutine layer |
| [`docs/DEPLOYMENT.md`](docs/DEPLOYMENT.md) | Deployment and operation |
| [`docs/QUIC-EVAL.md`](docs/QUIC-EVAL.md) | QUIC stack evaluation |
| [`docs/SUPPORTED_PLATFORMS.md`](docs/SUPPORTED_PLATFORMS.md) | Platform support and baselines |
| [`docs/PLAN-PCDN-SERVICES.md`](docs/PLAN-PCDN-SERVICES.md) | PCDN control plane: seven services, batches S1–S8, Redis pools, landing records |
| [`docs/RUNBOOK-PCDN.md`](docs/RUNBOOK-PCDN.md) | PCDN v1 operations runbook: deployment steps, alerts, rollback |
| [`docs/PLAN-CHAT-SERVICE.md`](docs/PLAN-CHAT-SERVICE.md) | Chat service on top of uvpp: one-shot identity, room lifecycle, batches P0–P4 |
| [`docs/PLAN-EVENT.md`](docs/PLAN-EVENT.md) | Event subscription convergence: `detail::Topic<T>`, coroutine streams and event-path rules |
| [`CHANGELOG.md`](CHANGELOG.md) | Release notes |

Most documents under `docs/` are written in Chinese; [`docs/BENCH-E2E.md`](docs/BENCH-E2E.md) and [`docs/PERF-NEXT.md`](docs/PERF-NEXT.md) are in English.

## License

MIT, see `LICENSE`. uvpp statically or dynamically links libuv (MIT); binary distributions must include libuv's license notice. See `THIRD_PARTY_NOTICES.md` for details.
