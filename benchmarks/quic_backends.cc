// Same-machine, same-window comparison of the three PEP-QUIC backends that ride
// the shared UDP socket (picoquic / ngtcp2 / xquic), with **no socket and no
// kernel in the loop**: two engines hand datagrams to each other through exactly
// the `Attach().send` / `FeedDatagram()` calls `P2pQuicDataTransport` uses.
//
// What it measures is therefore the cost of the adapter plus the QUIC stack
// itself - framing, header protection, TLS 1.3 records, ACK generation, stream
// bookkeeping.  It is not a network benchmark: loopback, netem, congestion and
// loss live in `docs/QUIC-EVAL.md`, which measures whole stacks over real UDP.
// Keep the two apart when quoting numbers.
//
// Usage: uvpp_bench_quic_backends [--mib N] [--chunk KiB] [--rounds R]
//
// SPDX-License-Identifier: MIT

#include <uvpp/p2p/p2p_transport.h>

#if defined(UVPP_HAS_PICOQUIC) && UVPP_HAS_PICOQUIC
#include <uvpp/p2p/picoquic_backend.h>
#endif
#if defined(UVPP_HAS_NGTCP2) && UVPP_HAS_NGTCP2
#include <uvpp/p2p/ngtcp2_backend.h>
#endif
#if defined(UVPP_HAS_XQUIC) && UVPP_HAS_XQUIC
#include <uvpp/p2p/xquic_backend.h>
#endif

#include "../tests/support/test_tls_certificate.h"

#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <vector>

using namespace uvpp;
using namespace uvpp::p2p;

using uvpp::Task;

namespace {

// ---------------------------------------------------------------------------
// Coroutine driving.
//
// The backends' Connect()/ReadChunk() never park on bytes that are already
// buffered: they complete inside the first resume.  When they do park, the
// backend wakes them itself - so a frame that parked is released here (which
// cancels its waiter) and the bench simply tries again after the next pump
// round.  Never resume a parked frame: the backend's Wake() resumes the same
// handle, and resuming it twice runs the body twice.
// ---------------------------------------------------------------------------

struct DrainStep {
  std::size_t bytes = 0;
  int error = 0;
  bool parked = false;
};

/// One synchronous `Stream::Read()` step.
DrainStep DrainOnce(Stream* stream) {
  DrainStep step;
  Task<Result<std::string>> task = stream->Read();
  auto handle = task.release();
  if (!handle) return step;
  using Ops = detail::FrameOpsFor<typename Task<Result<std::string>>::promise_type>;
  handle.resume();
  if (!handle.promise().done) {
    step.parked = true;
    Ops::Release(handle);
    return step;
  }
  auto& res = handle.promise().result;
  if (!res.has_value() || !res->has_value()) {
    step.error = res.has_value() ? res->error() : static_cast<int>(UV_EINVAL);
  } else {
    step.bytes = (*res)->size();
  }
  Ops::Release(handle);
  return step;
}

struct Cpu {
  double user_ms = 0;
  double sys_ms = 0;
};

Cpu CpuNow() {
  rusage ru{};
  ::getrusage(RUSAGE_SELF, &ru);
  Cpu c;
  c.user_ms = ru.ru_utime.tv_sec * 1000.0 + ru.ru_utime.tv_usec / 1000.0;
  c.sys_ms = ru.ru_stime.tv_sec * 1000.0 + ru.ru_stime.tv_usec / 1000.0;
  return c;
}

std::string TempPem(const char* suffix, const char* body) {
  std::string path = "/tmp/uvpp-qbench-" + std::to_string(::getpid()) + suffix;
  std::ofstream(path) << body;
  return path;
}

/// One backend under test: how to build it and how to push its engine forward.
struct Kind {
  const char* name = "";
  std::function<Result<std::shared_ptr<P2pQuicBackend>>(bool server, const std::string& cert,
                                                        const std::string& key,
                                                        const Endpoint& local)>
      make;
  std::function<int(P2pQuicBackend&)> pump;  ///< 0 when the backend has no Pump()
  /// The three backends expose the identical QueueStreamData, but on their own
  /// concrete type rather than on P2pQuicBackend, so it is part of the descriptor.
  std::function<int(P2pQuicBackend&, std::uint64_t, std::string_view, bool)> queue;
};

struct Wiring {
  P2pQuicBackend* self = nullptr;
  P2pQuicBackend* peer = nullptr;
  Endpoint self_ep{};
  Endpoint peer_ep{};
  std::uint64_t datagrams = 0;
  std::uint64_t wire_bytes = 0;
  /// Datagrams this side has emitted and the peer has not seen yet.  A real
  /// socket never delivers inside the send call, and delivering inside it here
  /// makes one side's engine run in the middle of the other's send loop.
  std::vector<std::vector<std::uint8_t>> queued;
};

/// Attaches one side and wires its `send` straight into the other side.
bool Attach(Wiring* w, P2pQuicBackend& self, P2pQuicBackend& peer, const Endpoint& self_ep,
            const Endpoint& peer_ep) {
  w->self = &self;
  w->peer = &peer;
  w->self_ep = self_ep;
  w->peer_ep = peer_ep;
  P2pQuicBackendContext ctx;
  ctx.session_id = 7;
  ctx.peer = peer_ep;
  ctx.alpn = "uvpp";
  ctx.max_datagram_bytes = kP2pQuicMaxDatagramBytes;
  ctx.send = [w](const Endpoint&, std::span<const std::uint8_t> datagram) {
    ++w->datagrams;
    w->wire_bytes += datagram.size();
    w->queued.emplace_back(datagram.begin(), datagram.end());
    return 0;
  };
  return self.Attach(std::move(ctx)).has_value();
}

/// Hands every queued datagram to the peer, including the ones the peer emits
/// while processing them.  `from` is the *sender*, i.e. this side's endpoint.
void DeliverAll(Wiring* w) {
  std::vector<std::vector<std::uint8_t>> batch;
  while (!w->queued.empty()) {
    batch.swap(w->queued);
    w->queued.clear();
    for (const auto& datagram : batch) w->peer->FeedDatagram(w->self_ep, datagram);
  }
}

struct Row {
  std::string name;
  double mib = 0;
  double seconds = 0;
  double mib_per_s = 0;
  double user_ms = 0;
  double sys_ms = 0;
  double cpu_ms_per_mib = 0;
  std::uint64_t datagrams = 0;
  std::uint64_t payload_bytes = 0;
  std::uint64_t wire_bytes = 0;
  double wire_overhead = 0;  ///< wire_bytes / payload_bytes
};

/// Runs one backend end to end.  Returns false when the stack refused to build or
/// handshake - the caller prints that as a row rather than aborting the table.
bool RunOne(const Kind& kind, const std::string& cert, const std::string& key, std::size_t mib,
            std::size_t chunk, Row* row) {
  row->name = kind.name;

  const Endpoint client_ep = Endpoint::LoopbackIpv4(43001);
  const Endpoint server_ep = Endpoint::LoopbackIpv4(43002);

  // Declared before the backends on purpose: the send callbacks point at these,
  // and a stack backend can still emit from its destructor, so the wiring has to
  // outlive the engines it feeds.
  Wiring cw;
  Wiring sw;
  auto server = kind.make(true, cert, key, server_ep);
  auto client = kind.make(false, cert, key, client_ep);
  if (!server || !client) {
    if (std::getenv("UVPP_QBENCH_DEBUG")) std::fprintf(stderr, "[%s] create failed s=%d c=%d\n", kind.name, (int)server.has_value(), (int)client.has_value());
    return false;
  }
  if (!Attach(&cw, **client, **server, client_ep, server_ep)) { if (std::getenv("UVPP_QBENCH_DEBUG")) std::fprintf(stderr, "[%s] attach c failed\n", kind.name); return false; }
  if (!Attach(&sw, **server, **client, server_ep, client_ep)) { if (std::getenv("UVPP_QBENCH_DEBUG")) std::fprintf(stderr, "[%s] attach s failed\n", kind.name); return false; }

  // Handshake: Connect() only queues the first flight, so each round pumps one
  // side and then delivers what it wrote.
  Result<void> connected = Error(UV_EIO);
  {
    Task<Result<void>> task = (*client)->Connect(server_ep);
    if (auto handle = task.release()) {
      handle.resume();
      if (handle.promise().done) connected = std::move(*handle.promise().result);
      detail::FrameOpsFor<Task<Result<void>>::promise_type>::Release(handle);
    }
  }
  if (!connected.has_value()) {
    if (std::getenv("UVPP_QBENCH_DEBUG")) std::fprintf(stderr, "[%s] connect failed: %d\n", kind.name, connected.error());
    return false;
  }
  for (int i = 0; i < 64 && (!(*client)->stats().tls13_verified || !(*server)->stats().tls13_verified); ++i) {
    kind.pump(**client);
    DeliverAll(&cw);
    kind.pump(**server);
    DeliverAll(&sw);
  }
  if (!(*client)->stats().tls13_verified || !(*server)->stats().tls13_verified) {
    if (std::getenv("UVPP_QBENCH_DEBUG")) std::fprintf(stderr, "[%s] tls13 not verified c=%d s=%d\n", kind.name, (int)(*client)->stats().tls13_verified, (int)(*server)->stats().tls13_verified);
    return false;
  }

  // The server side of the stream exists as soon as the client opens it, which
  // happens on the first queued byte.
  std::vector<char> payload(chunk, 'x');

  // The server side of the stream does not exist until the client's first bytes
  // arrive, so it is looked up on every pump round.
  std::uint64_t received = 0;
  std::uint64_t rounds = 0;
  std::uint64_t queues = 0;
  std::uint64_t chunks = 0;

  const std::uint64_t target = static_cast<std::uint64_t>(mib) << 20;
  const Cpu cpu_before = CpuNow();
  const auto start = std::chrono::steady_clock::now();

  std::uint64_t queued = 0;
  std::uint64_t progress = 0;
  int stalls = 0;

  const bool prof = std::getenv("UVPP_QBENCH_PROF") != nullptr;
  auto ns = []() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); };
  long long t_queue = 0, t_pump_c = 0, t_del_c = 0, t_pump_s = 0, t_del_s = 0, t_drain = 0;
  while (received < target) {
    ++rounds;
    // Fill the stream.  QueueStreamData returns 0 for "accepted" and UV_EAGAIN
    // when the backend's own buffer is full; both are normal, the difference is
    // that the second one needs a pump round before anything more is accepted.
    const std::size_t before = queued;
    long long t0 = prof ? ns() : 0;
    while (queued < target) {
      const int rc = kind.queue(**client, 0,
                                std::string_view(payload.data(), payload.size()), false);
      if (rc != 0) break;
      queued += payload.size();
    }
    long long t1 = prof ? ns() : 0;
    kind.pump(**client);
    long long t2 = prof ? ns() : 0;
    DeliverAll(&cw);
    long long t3 = prof ? ns() : 0;
    kind.pump(**server);
    long long t4 = prof ? ns() : 0;
    DeliverAll(&sw);
    long long t5 = prof ? ns() : 0;
    if (auto st = (*server)->stream()) {
      for (int i = 0; i < 8192; ++i) {
        const DrainStep step = DrainOnce(st.get());
        if (std::getenv("UVPP_QBENCH_DEBUG") && received == 0 && i < 3) {
          std::fprintf(stderr, "[%s] drain parked=%d err=%d bytes=%zu\n", kind.name, (int)step.parked, step.error, step.bytes);
        }
        if (step.parked) break;
        if (step.error != 0) break;
        if (step.bytes == 0) break;
        received += step.bytes;
        ++chunks;
        if (received >= target) break;
      }
    }
    if (prof) {
      long long t6 = ns();
      t_queue += t1 - t0; t_pump_c += t2 - t1; t_del_c += t3 - t2;
      t_pump_s += t4 - t3; t_del_s += t5 - t4; t_drain += t6 - t5;
    }
    if (std::getenv("UVPP_QBENCH_DEBUG") && rounds <= 3) {
      std::fprintf(stderr, "[%s] round=%llu queued=%llu received=%llu\n", kind.name, (unsigned long long)rounds,
                   (unsigned long long)queued, (unsigned long long)received);
    }
    if (queued != before) ++queues;
    if (queued == before && received < target) {
      // No progress: a real event loop would now sleep until the next socket
      // event or stack timer.  The stacks time their ACK delay and PTO off the
      // wall clock, so a tight spin never lets those timers fire.
      if (++stalls > 20000) return false;  // dead peer: give up instead of hanging
      if (progress != received) std::this_thread::sleep_for(std::chrono::microseconds(100));
    } else {
      stalls = 0;
    }
    progress = received;
  }

  const auto elapsed = std::chrono::steady_clock::now() - start;
  const Cpu cpu_after = CpuNow();

  row->mib = static_cast<double>(mib);
  row->seconds = std::chrono::duration<double>(elapsed).count();
  row->mib_per_s = row->seconds > 0 ? row->mib / row->seconds : 0;
  row->user_ms = cpu_after.user_ms - cpu_before.user_ms;
  row->sys_ms = cpu_after.sys_ms - cpu_before.sys_ms;
  row->cpu_ms_per_mib = (row->user_ms + row->sys_ms) / static_cast<double>(mib);
  row->datagrams = cw.datagrams + sw.datagrams;
  row->payload_bytes = received;
  row->wire_bytes = cw.wire_bytes + sw.wire_bytes;
  row->wire_overhead = received > 0 ? static_cast<double>(row->wire_bytes) / received : 0;

  if (std::getenv("UVPP_QBENCH_DEBUG") != nullptr && prof != false) {
    std::fprintf(stderr, "[%s] rounds=%llu queues=%llu chunks=%llu stalls=%d recv=%llu\n",
                 kind.name, (unsigned long long)rounds, (unsigned long long)queues,
                 (unsigned long long)chunks, stalls, (unsigned long long)received);
    std::fprintf(stderr, "[%s] ms: queue=%.0f pump_c=%.0f del_c=%.0f pump_s=%.0f del_s=%.0f drain=%.0f\n",
                 kind.name, t_queue / 1e6, t_pump_c / 1e6, t_del_c / 1e6, t_pump_s / 1e6, t_del_s / 1e6, t_drain / 1e6);
  }
  (*client)->Close();
  (*server)->Close();
  return true;
}

std::vector<Kind> Kinds() {
  std::vector<Kind> kinds;
#if defined(UVPP_HAS_PICOQUIC) && UVPP_HAS_PICOQUIC
  kinds.push_back(Kind{
      "picoquic",
      [](bool server, const std::string& cert, const std::string& key, const Endpoint& local) {
        P2pPicoquicOptions o;
        o.local = local;
        if (server) {
          o.cert_file = cert;
          o.key_file = key;
        }
        auto made = P2pPicoquicBackend::Create(nullptr, std::move(o));
        if (!made) return Result<std::shared_ptr<P2pQuicBackend>>(Error(made.error()));
        return Result<std::shared_ptr<P2pQuicBackend>>(
            std::static_pointer_cast<P2pQuicBackend>(std::move(*made)));
      },
      [](P2pQuicBackend& b) { return static_cast<P2pPicoquicBackend&>(b).Pump(); },
      [](P2pQuicBackend& b, std::uint64_t id, std::string_view data, bool fin) {
        return static_cast<P2pPicoquicBackend&>(b).QueueStreamData(id, data, fin);
      }});
#endif
#if defined(UVPP_HAS_NGTCP2) && UVPP_HAS_NGTCP2
  kinds.push_back(Kind{
      "ngtcp2",
      [](bool server, const std::string& cert, const std::string& key, const Endpoint& local) {
        P2pNgtcp2Options o;
        o.local = local;
        if (server) {
          o.cert_file = cert;
          o.key_file = key;
        }
        auto made = P2pNgtcp2Backend::Create(nullptr, std::move(o));
        if (!made) return Result<std::shared_ptr<P2pQuicBackend>>(Error(made.error()));
        return Result<std::shared_ptr<P2pQuicBackend>>(
            std::static_pointer_cast<P2pQuicBackend>(std::move(*made)));
      },
      [](P2pQuicBackend& b) { return static_cast<P2pNgtcp2Backend&>(b).Pump(); },
      [](P2pQuicBackend& b, std::uint64_t id, std::string_view data, bool fin) {
        return static_cast<P2pNgtcp2Backend&>(b).QueueStreamData(id, data, fin);
      }});
#endif
#if defined(UVPP_HAS_XQUIC) && UVPP_HAS_XQUIC
  kinds.push_back(Kind{
      "xquic",
      [](bool server, const std::string& cert, const std::string& key, const Endpoint& local) {
        P2pXquicOptions o;
        o.server = server;
        o.local = local;
        if (server) {
          o.cert_file = cert;
          o.key_file = key;
        }
        auto made = P2pXquicBackend::Create(nullptr, std::move(o));
        if (!made) return Result<std::shared_ptr<P2pQuicBackend>>(Error(made.error()));
        return Result<std::shared_ptr<P2pQuicBackend>>(
            std::static_pointer_cast<P2pQuicBackend>(std::move(*made)));
      },
      [](P2pQuicBackend& b) { return static_cast<P2pXquicBackend&>(b).Pump(); },
      [](P2pQuicBackend& b, std::uint64_t id, std::string_view data, bool fin) {
        return static_cast<P2pXquicBackend&>(b).QueueStreamData(id, data, fin);
      }});
#endif
  return kinds;
}

}  // namespace

int main(int argc, char** argv) {
  std::size_t mib = 64;
  std::size_t chunk_kib = 16;
  int repeat = 3;
  for (int i = 1; i + 1 < argc; i += 2) {
    if (std::strcmp(argv[i], "--mib") == 0) {
      mib = static_cast<std::size_t>(std::atoi(argv[i + 1]));
    } else if (std::strcmp(argv[i], "--chunk") == 0) {
      chunk_kib = static_cast<std::size_t>(std::atoi(argv[i + 1]));
    } else if (std::strcmp(argv[i], "--rounds") == 0) {
      repeat = std::atoi(argv[i + 1]);
    }
  }
  if (mib == 0) mib = 64;
  if (chunk_kib == 0) chunk_kib = 16;
  if (repeat <= 0) repeat = 3;

  const std::string cert = TempPem("-cert.pem", uvpp_test::kTestCertificatePem);
  const std::string key = TempPem("-key.pem", uvpp_test::kTestPrivateKeyPem);

  std::printf("in-process, no socket: %zu MiB per run, %zu KiB chunks, %d rounds\n",
              mib, chunk_kib, repeat);
  std::printf("%-10s %10s %10s %12s %10s %10s %10s %8s\n", "backend", "MiB/s", "sec", "datagrams",
              "user ms", "sys ms", "cpu/MiB", "wire/pay");

  // Rounds alternate across the backends (A B C A B C ...) rather than running
  // one backend to completion first: this box is a shared 2-vCPU VM whose
  // background load drifts by 2-3x over a minute, so a block-per-backend order
  // would hand whichever backend ran first a different machine than the last.
  const std::vector<Kind> kinds = Kinds();
  std::vector<Row> best(kinds.size());
  std::vector<bool> have(kinds.size(), false);
  for (int r = 0; r < repeat; ++r) {
    for (std::size_t i = 0; i < kinds.size(); ++i) {
      Row row;
      if (!RunOne(kinds[i], cert, key, mib, chunk_kib * 1024, &row)) continue;
      if (!have[i] || row.mib_per_s > best[i].mib_per_s) best[i] = row;
      have[i] = true;
    }
  }
  bool any = false;
  for (std::size_t i = 0; i < kinds.size(); ++i) {
    if (!have[i]) {
      std::printf("%-10s  build or handshake failed\n", kinds[i].name);
      continue;
    }
    any = true;
    const Row& chosen = best[i];
    std::printf("%-10s %10.1f %10.3f %12llu %10.1f %10.1f %10.2f %8.3f\n", chosen.name.c_str(),
                chosen.mib_per_s, chosen.seconds,
                static_cast<unsigned long long>(chosen.datagrams), chosen.user_ms, chosen.sys_ms,
                chosen.cpu_ms_per_mib, chosen.wire_overhead);
  }

  std::remove(cert.c_str());
  std::remove(key.c_str());
  return any ? 0 : 1;
}
