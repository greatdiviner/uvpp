# uvpp

**A C++23 coroutine network stack built on libuv.** Handles are `std::shared_ptr`-owned and close on destruction; the coroutine layer (`Task` / `Channel` / `WaitGroup` / `UVPP_GO` / `UVPP_DEFER` / `Select`) reads like Go; **the library never uses C++ exceptions** — errors are libuv's negative error codes and `uvpp::Result<T>`, nothing else.

One API for TCP, UDP, Unix pipes, KCP, HTTP/1.1, WebSocket, TLS, DTLS 1.2, ICE / STUN / TURN, NAT-PMP / PCP, a signaling channel and a PCDN resource catalog.

[中文](README.zh-CN.md) · [Full API reference](docs/API-REFERENCE.md) · [Design](docs/DESIGN.md) · [Benchmarks](docs/BENCH-IO-PATH.md) · [Changelog](CHANGELOG.md)

## Measured performance

Single core, loopback, one 2-vCPU VM, server and client pinned to separate cores (`taskset`), alternating rounds, medians:

| Workload | uvpp | Baseline | Ratio |
| --- | --- | --- | --- |
| HTTP/1.1 keep-alive, 1 KiB response | **115,833 QPS** | nginx 1.18 (static file, `sendfile on`) 66,167 QPS | **175%** |
| Raw echo, 64 B round trip | **220,517 QPS** | hand-written epoll reference (~200 lines of C) 134,375 QPS | **164%** |
| HTTP/1.1 gzip, 1 KiB body | **61,500 QPS** | nginx 1.18 (`gzip on`, level 6) 51,500 QPS | **119%** |
| WebSocket echo, 4 KiB text frame | **108,000 msg/s** | uWebSockets (compression off) 126,000–161,000 | **70–85%** |

How to read those numbers:

- The HTTP figure is the median of **three independent runs**: 161% / 197% / 175%. The uvpp arm ranged 103k–159k (±20%), so only medians are quoted — never the best single run.
- nginx drifts between rounds too (66k–71k). **Numbers from different times are not comparable**; only same-window alternating runs are.
- On this 2-vCPU host **4 connections already reach the plateau** (112,519 QPS); going to 128 connections leaves it at 106k–117k. One core is saturated — not a concurrency or scheduling limit.
- io_uring was measured and rejected (1.23x peak, 0.95x median on sockets), so the transport was not replaced; the remaining 2–3% in user space is below the ±20% noise and was left alone.
- WebSocket is the one row where a competitor is ahead: 4 KiB frames reach 70–85% of uWebSockets, because `ReadMessage` hands the caller an owned string (two copies) while uWebSockets parses in place. 64 KiB frames are level. Numbers depend on pipeline depth — 1 measures round-trip latency, 8–16 measures throughput, and they differ by 2x.
- So **175% is the ceiling for "single core + libuv + TCP loopback"**. Going higher means changing the premise: more cores (`LoopPool` + `UV_TCP_REUSEPORT`, code path already there) or a different transport. Method and raw data: [`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md).

## How it differs from other libraries

In one line: **a C++23 coroutine network stack on top of libuv**, not "yet another RAII wrapper". Beyond TCP/UDP/pipe/KCP/HTTP/WS it ships ICE/STUN/TURN traversal, a signaling channel and a PCDN block cache — three things the C++ ecosystem has no drop-in replacement for. The mental model is Go's: `net.Dialer` maps to `Dialer`, `pion` to `ice::Agent`, `http.Server` to `http::Server`.

| What you might use instead | What it is good at | How uvpp differs |
| --- | --- | --- |
| **uvw** | RAII wrappers for libuv, header-only, C++17 | uvpp adds coroutines (`Task`/`Channel`/`WaitGroup`/`UVPP_GO`), a uniform `Client`/`Server`/`Session` facade across six transports, HTTP/WS/KCP, ICE and signaling |
| **Boost.Asio (+ Beast)** | Mature reactor, executors and ecosystem; HTTP/WS via Beast | No template-expansion tax; one error model only (`int` error codes + `Result<T>`, no exceptions anywhere, enforced in CI); KCP and NAT traversal built in, which Asio makes you assemble yourself |
| **Drogon / Pistache** | Batteries-included HTTP frameworks (routing, ORM, templates, AOP) | uvpp is transport and protocol only, no ORM or templates; in exchange it gives you pipe/KCP/UDP/WS and NAT traversal, which Drogon does not |
| **libjuice / libnice + coturn** | ICE, TURN, plain C | uvpp includes ICE (RFC 8445), RFC 5780 mapping/filtering behavior discovery, NAT-PMP/PCP and a TURN client, sharing one coroutine layer and one error model with signaling and transports |
| **Seastar** | Share-nothing maximum throughput | uvpp uses a libuv loop + `LoopPool` (one `SO_REUSEPORT` listener per worker), runs on Windows/macOS/iOS/Android, and needs no kernel tuning |
| **nginx / raw epoll** | Mature, stable, dependency-free HTTP server and event loop | uvpp is **175%** of nginx and **164%** of a hand-written epoll reference in single-core HTTP throughput (previous section) — and the same codebase can add WebSocket, a custom binary protocol and NAT traversal |

**Do not use uvpp if**:

- you only need an HTTP server — Drogon has a wider feature surface, or just use nginx;
- you need HTTP/2 or HTTP/3 — only HTTP/1.1 and WebSocket are here (QUIC was evaluated and measured, see `docs/QUIC-EVAL.md`, off by default);
- your toolchain is stuck on C++17 — without coroutines uvpp's main value is gone, use uvw;
- you need multi-core linear scaling of throughput — one core is already at the ceiling (`docs/BENCH-IO-PATH.md`); go further with `LoopPool` + `SO_REUSEPORT` across processes, or move to the io_uring / Seastar line;
- you need 100k connections on Windows — supported, but only Linux x86_64 has been load-tested (`docs/HTTP-WS-TLS-AUDIT-FINAL.md`).

## Where it fits

- **Long-connection gateways / front ends**: HTTP/1.1, WebSocket and your own binary protocol on one loop, with a `Session`/`GracefulStop` shell to wind down.
- **P2P and NAT traversal**: ICE (RFC 8445), STUN behavior discovery (RFC 5780), a TURN client, NAT-PMP / PCP — no libjuice + coturn assembly required.
- **Servers with your own protocol**: `tlv` tagged-field codec, `Codec` framing, filter chains, KCP reliable UDP transport — all behind the same `Stream` abstraction as TCP.
- **Consistent cross-platform**: Windows x86_64, Linux x86_64/aarch64, Android arm64-v8a, macOS arm64, iOS arm64 — one CMake setup.
- **Go-style C++**: `Task` / `Channel` / `Select` / `Context` / `ErrGroup` / `WaitGroup`, coroutine frames destroyed with their scope.
- **PCDN and signaling**: signaling channel, resource catalog sync, node block cache and scheduler, two-level verification — all implemented in the repo.

## Requirements and platforms

- Language / compilers: **C++23**, GCC ≥ 11, Clang ≥ 16, MSVC ≥ 19.35 (VS 2022 17.5); below that, configure fails with a plain-language error. No third-party dependencies besides libuv; the library target compiles with `-fno-exceptions` / `/EHs-c-` by default.
- libuv: **v1.53.0** (CMake default, override with `UVPP_LIBUV_TAG`); minimum 1.41.0.
- Platforms and architectures: Windows x86_64, Linux x86_64 / aarch64, Android arm64-v8a, macOS arm64, iOS arm64 (details in `docs/SUPPORTED_PLATFORMS.md`).

## Quick start

```bash
cmake --preset linux-x64
cmake --build --preset linux-x64
ctest --test-dir build/linux-x64
```

CMake integration (FetchContent / `find_package` / `add_subdirectory`), the smallest examples, and the per-module API with threading rules are in [`docs/API-REFERENCE.md`](docs/API-REFERENCE.md); runnable examples live in `examples/`.

## Documentation map

| Document | Contents |
| --- | --- |
| [`docs/API-REFERENCE.md`](docs/API-REFERENCE.md) | Full API reference: error model, type suffixes and selection, capability table, per-module details and examples |
| [`docs/BENCH-IO-PATH.md`](docs/BENCH-IO-PATH.md) | Benchmarks: method, per-round numbers, syscall cost, ceiling and remaining headroom |
| [`docs/DESIGN.md`](docs/DESIGN.md) | Design contracts and trade-offs |
| [`docs/GO-COOKBOOK.md`](docs/GO-COOKBOOK.md) | Using the Go-style coroutine layer |
| [`docs/DEPLOYMENT.md`](docs/DEPLOYMENT.md) | Deployment and operation |
| [`docs/QUIC-EVAL.md`](docs/QUIC-EVAL.md) | QUIC stack evaluation |
| [`docs/SUPPORTED_PLATFORMS.md`](docs/SUPPORTED_PLATFORMS.md) | Platform support and baselines |
| [`CHANGELOG.md`](CHANGELOG.md) | Release notes |

All documents below the README are currently written in Chinese.

## License

MIT, see `LICENSE`. uvpp statically or dynamically links libuv (MIT); binary distributions must include libuv's license notice. See `THIRD_PARTY_NOTICES.md` for details.
