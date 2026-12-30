// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT
//
// io_path: the hot path, measured rather than argued about.
//
// Two roles so the client and the server can run on separate cores (a single
// process on a 2-core box measures the client's work as much as the server's):
//
//   taskset -c 0 uvpp_bench_io_path --mode server --port 18080 --body 1024
//   taskset -c 1 uvpp_bench_io_path --mode client --port 18080 --conns 32 --requests 2000
//
// What it reports, and why these three:
//
//   * qps         - throughput; comparable only on the same machine, same build.
//   * p50 / p99   - a faster mean with a worse tail is a regression in disguise.
//   * alloc/req   - how many heap allocations one keep-alive request costs, both
//                   sides included. This is the number that does not move when the
//                   machine is noisy, which is why `--assert-alloc-per-request` is
//                   the only gate this binary fails on.
//
// Every allocation goes through the counters below (global operator new), so the
// number is exact, not sampled. Reported numbers are the client side; the server
// runs in its own process so the two do not fight for one core.

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>
#include "../src/web/ws_prof.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <errno.h>
#include <sys/time.h>
#include <signal.h>
#include <ucontext.h>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <dlfcn.h>
#define UVPP_BENCH_HAS_DLADDR 1
#endif

namespace {

// --- allocation counters ----------------------------------------------------

std::atomic<bool> g_counting{false};
std::atomic<std::uint64_t> g_allocs{0};
std::atomic<std::uint64_t> g_bytes{0};

// Size histogram: a bucket tells you *what* is allocating. A spike at 64 B is a
// control block, 4 KiB is a page-sized string, 16 KiB is a read buffer...
constexpr int kBuckets = 14;
constexpr std::size_t kBucketEdge[kBuckets] = {32,   64,    128,   256,    512,    1024,   2048,
                                               4096, 8192,  16384, 32768,  65536,  262144, 1048576};
std::atomic<std::uint64_t> g_hist[kBuckets];

// Call-site attribution: the histogram says how big, this says from where. Only
// worth its cost while diagnosing, so it is off unless UVPP_BENCH_SITES=1. The
// returned address is normalised with dladdr() into "module+offset", which is
// what addr2line wants and what survives PIE/ASLR.
#if defined(UVPP_BENCH_HAS_DLADDR)
constexpr std::size_t kSiteSlots = 8192;
struct SiteSlot {
  std::atomic<std::uintptr_t> addr{0};
  std::atomic<std::uint64_t> count{0};
  std::atomic<std::uint64_t> bytes{0};
};
SiteSlot g_sites[kSiteSlots];
std::atomic<bool> g_sites_on{false};

inline void RecordSite(std::uintptr_t ra, std::size_t n) noexcept {
  if (ra == 0) return;
  std::size_t i = (ra >> 4) % kSiteSlots;
  for (std::size_t probe = 0; probe < 64; ++probe, i = (i + 1) % kSiteSlots) {
    std::uintptr_t expected = 0;
    if (g_sites[i].addr.compare_exchange_strong(expected, ra, std::memory_order_relaxed)) {
      g_sites[i].count.fetch_add(1, std::memory_order_relaxed);
      g_sites[i].bytes.fetch_add(n, std::memory_order_relaxed);
      return;
    }
    if (expected == ra) {
      g_sites[i].count.fetch_add(1, std::memory_order_relaxed);
      g_sites[i].bytes.fetch_add(n, std::memory_order_relaxed);
      return;
    }
  }
}
#endif

inline void CountAlloc(std::size_t n, std::uintptr_t ra = 0) noexcept {
  if (g_counting.load(std::memory_order_relaxed)) {
    g_allocs.fetch_add(1, std::memory_order_relaxed);
    g_bytes.fetch_add(n, std::memory_order_relaxed);
    int b = 0;
    while (b < kBuckets - 1 && n > kBucketEdge[b]) ++b;
    g_hist[b].fetch_add(1, std::memory_order_relaxed);
#if defined(UVPP_BENCH_HAS_DLADDR)
    if (g_sites_on.load(std::memory_order_relaxed)) RecordSite(ra, n);
#endif
  }
}

}  // namespace

void* operator new(std::size_t n) {
  CountAlloc(n, reinterpret_cast<std::uintptr_t>(__builtin_return_address(0)));
  void* p = std::malloc(n == 0 ? 1 : n);
  if (p == nullptr) {
    std::abort();
  }
  return p;
}

void* operator new[](std::size_t n) { return ::operator new(n); }

void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
  CountAlloc(n, reinterpret_cast<std::uintptr_t>(__builtin_return_address(0)));
  return std::malloc(n == 0 ? 1 : n);
}

void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return ::operator new(n); }

void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace {

using namespace std::chrono_literals;

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Task;
using uvpp::Tcp;
using uvpp::TcpStream;
using uvpp::http::Connection;
using uvpp::http::Method;
using uvpp::http::Request;

struct Options {
  std::string mode = "client";
  int port = 18080;
  int conns = 32;
  int requests = 2000;
  std::size_t body = 1024;
  std::string file;  // --file: source for --mode echo-file
  // --request-size N: in echo-client, bytes to send per request when it differs
  // from the bytes expected back. A small request with a large reply is the shape
  // of a file server, and sending the reply size as the request is what deadlocked
  // the first sendfile measurement (both sides blocking on the other's buffer).
  std::size_t request_size = 0;
  std::string send_mode;  // --send-mode vectored|sendmsg|zerocopy (echo-buffer only)
  std::size_t min_sendfile = 20 * 1024;  // --min-sendfile: RespondFile crossover
  int assert_alloc_per_request = -1;
  long tasks = 200000;  // --mode task-cost
  int workers = 1;       // --workers: loops (and listeners) sharing one port
  bool latency = true;  // --no-latency: do not read the clock per request
  // --pipeline N: send N requests before reading any of them. Round-trip tests
  // measure the latency-bound shape; a real server is usually asked for N at a
  // time over one connection, and that shape is what tells the library's own
  // cost apart from the one-per-iteration cost of the event backend.
  int pipeline = 1;
  // --coalesce: in echo-client, put the whole pipeline batch into one Write
  // instead of one Write per 64 B request. This exists to separate "the server
  // reads too small" from "the client writes too small": with per-request writes
  // the batch reaches the peer as several TCP segments, so one server read
  // averages ~3 requests no matter how good the server is.
  bool coalesce = false;
  // --bulk-read: in echo-client, drain the whole batch with one ReadExactly
  // instead of one per 64 B. Pairs with --coalesce; without it the client's own
  // per-request coroutine resume becomes the ceiling and hides the server.
  bool bulk_read = false;
};

/// Default HTTP idle timeout for the bench server; `--idle-timeout-ms 0` turns
/// the per-request deadline off entirely, which is how its remaining cost is
/// measured.
std::int64_t g_idle_timeout_ms = 60'000;

std::string g_body;  // answered verbatim; sized once, never per request
// Extra dead routes registered *before* `/`, so the target is the last entry in
// the routing table. Line 1 of the table is O(1) for any implementation; the
// last is where a linear scan and a hash index diverge.
std::int64_t g_routes = 0;
// --gzip: server enables response compression, client advertises it. Off by
// default because uvpp's default is off (BREACH), and a benchmark that silently
// measured the other policy would be comparing the wrong things.
bool g_gzip = false;
// --close: one request per connection. The request carries `Connection: close`,
// the server answers with `Connection: close`, and the client loop reconnects -
// so this cell measures accept + teardown, which keep-alive cells never touch.
bool g_close = false;
// --tls <cert.pem> <key.pem>: wrap every connection in TLS. Combined with
// --mode ws-echo this is WSS without a separate mode.
std::string g_tls_cert;
std::string g_tls_key;
bool g_tls_fd = false;
// --ws-deflate: negotiate permessage-deflate on /ws (WSS or plain WS).
bool g_ws_deflate = false;
// --ws-takeover: keep the deflate window across messages (uWebSockets' mode).
bool g_ws_takeover = false;
// --https: the HTTP client dials with TLS (verify off, self-signed cert).
bool g_https = false;

// --- server -----------------------------------------------------------------

Task<void> Serve(std::shared_ptr<uvpp::http::Server> server) { co_await server->Serve(); }

// --- client -----------------------------------------------------------------

struct ClientStats {
  Loop* loop = nullptr;
  std::size_t total = 0;      // requests that must complete
  std::size_t finished = 0;
  std::size_t errors = 0;
  std::vector<std::uint64_t> latency_ns;
  std::chrono::steady_clock::time_point t0{};
  std::chrono::steady_clock::time_point t1{};
  bool stopped = false;
};

void Finish(ClientStats* stats) {
  stats->t1 = std::chrono::steady_clock::now();
  if (!stats->stopped) {
    stats->stopped = true;
    stats->loop->Stop();
  }
}

std::shared_ptr<uvpp::TlsContext> ClientTlsContext() {
  static std::shared_ptr<uvpp::TlsContext> cached;
  if (cached == nullptr) {
    uvpp::TlsOptions options;
    options.role = uvpp::TlsRole::kClient;
    options.verify_peer = false;  // self-signed, loopback: verification is not what we measure
    int error = 0;
    cached = uvpp::TlsContext::Create(options, &error);
  }
  return cached;
}

Task<void> Drive(ClientStats* stats, Endpoint target, int requests, bool latency) {
  Request request;
  request.SetMethod(Method::kGet);
  request.target = "/";
  request.headers.Set("Host", "127.0.0.1");
  if (g_gzip) request.headers.Set("Accept-Encoding", "gzip");
  if (g_close) request.headers.Set("Connection", "close");

  int done = 0;
  int errors = 0;
  std::shared_ptr<Tcp> tcp;
  std::shared_ptr<TcpStream> stream;
  std::shared_ptr<Connection> connection;

  while (done < requests) {
    if (!connection) {
      // (Re)connect. A server is free to close a keep-alive connection at any
      // point -- nginx does it every `keepalive_requests` (100 by default) -- and
      // a client that treats that as an error measures the close, not the server.
      int error = 0;
      tcp = Tcp::Create(Loop::Current(), &error);
      stream = tcp ? TcpStream::Create(tcp) : nullptr;
      if (stream == nullptr) {
        ++errors;
        break;
      }
      auto connected = co_await uvpp::ConnectTo(tcp.get(), target);
      if (!connected) {
        ++errors;
        break;
      }
      std::shared_ptr<uvpp::Stream> wire = stream;
      if (g_https) {
        int tls_error = 0;
        auto tls = uvpp::TlsStream::Create(stream, ClientTlsContext(), &tls_error, "localhost");
        if (tls == nullptr) {
          ++errors;
          break;
        }
        auto handshake = co_await tls->Handshake();
        if (!handshake) {
          ++errors;
          break;
        }
        wire = tls;
      }
      connection = Connection::Create(wire);
      if (!connection) {
        ++errors;
        break;
      }
    }

    const auto begin = latency ? std::chrono::steady_clock::now()
                               : std::chrono::steady_clock::time_point{};
    auto wrote = co_await connection->WriteRequest(request, "");
    if (!wrote) {
      stats->errors += 1;
      break;
    }
    auto response = co_await connection->ReadResponse();
    if (!response) {
      stats->errors += 1;
      break;
    }
    auto body = co_await connection->ReadBody();
    if (!body) {
      stats->errors += 1;
      break;
    }
    if (latency) {
      const auto end = std::chrono::steady_clock::now();
      stats->latency_ns.push_back(static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count()));
    }
    stats->finished += 1;
    ++done;
    if (!connection->keep_alive()) {
      stream->Close();
      connection.reset();
      stream.reset();
      tcp.reset();
    }
    if (stats->finished >= stats->total) {
      Finish(stats);
      if (stream) stream->Close();
      co_return;
    }
  }

  if (stream) stream->Close();
  stats->errors += static_cast<std::size_t>(errors);
  if (done < requests) stats->finished += static_cast<std::size_t>(requests - done);
  if (stats->finished >= stats->total) Finish(stats);
}

double Percentile(std::vector<std::uint64_t> values, double p) {
  if (values.empty()) {
    return 0.0;
  }
  const std::size_t index =
      static_cast<std::size_t>((p / 100.0) * static_cast<double>(values.size() - 1));
  std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(index), values.end());
  return static_cast<double>(values[index]) / 1000.0;  // us
}

Options ParseOptions(int argc, char** argv) {
  Options options;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    auto next = [&]() -> std::string_view {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "missing value for %s\n", argv[i]);
        std::exit(2);
      }
      return argv[++i];
    };
    if (arg == "--workers") {
      options.workers = static_cast<int>(std::strtol(next().data(), nullptr, 10));
      if (options.workers < 1) options.workers = 1;
    } else if (arg == "--mode") {
      options.mode = std::string(next());
    } else if (arg == "--port") {
      options.port = std::atoi(std::string(next()).c_str());
    } else if (arg == "--conns") {
      options.conns = std::atoi(std::string(next()).c_str());
    } else if (arg == "--requests") {
      options.requests = std::atoi(std::string(next()).c_str());
    } else if (arg == "--request-size") {
      options.request_size = static_cast<std::size_t>(std::atoll(std::string(next()).c_str()));
    } else if (arg == "--send-mode") {
      options.send_mode = std::string(next());
    } else if (arg == "--min-sendfile") {
      options.min_sendfile = static_cast<std::size_t>(std::atoll(std::string(next()).c_str()));
    } else if (arg == "--file") {
      options.file = next();
    } else if (arg == "--body") {
      options.body = static_cast<std::size_t>(std::atoll(std::string(next()).c_str()));
    } else if (arg == "--idle-timeout-ms") {
      g_idle_timeout_ms = std::atoll(std::string(next()).c_str());
    } else if (arg == "--routes") {
      g_routes = std::atoll(std::string(next()).c_str());
    } else if (arg == "--gzip") {
      g_gzip = true;
    } else if (arg == "--close") {
      g_close = true;
    } else if (arg == "--https") {
      g_https = true;
    } else if (arg == "--ws-deflate") {
      g_ws_deflate = true;
    } else if (arg == "--ws-takeover") {
      g_ws_takeover = true;
    } else if (arg == "--tls") {
      g_tls_cert = next();
      g_tls_key = next();
    } else if (arg == "--tls-fd") {
      g_tls_fd = true;
    } else if (arg == "--no-latency") {
      options.latency = false;
    } else if (arg == "--coalesce") {
      options.coalesce = true;
    } else if (arg == "--bulk-read") {
      options.bulk_read = true;
    } else if (arg == "--pipeline") {
      options.pipeline = std::atoi(std::string(next()).c_str());
      if (options.pipeline < 1) options.pipeline = 1;
    } else if (arg == "--tasks") {
      options.tasks = std::atol(std::string(next()).c_str());
    } else if (arg == "--assert-alloc-per-request") {
      options.assert_alloc_per_request = std::atoi(std::string(next()).c_str());
    } else {
      std::fprintf(stderr, "unknown argument: %s\n", argv[i]);
      std::exit(2);
    }
  }
  return options;
}

std::string ReadWholeFile(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return {};
  std::string out;
  char buffer[8192];
  for (;;) {
    const std::size_t got = std::fread(buffer, 1, sizeof buffer, f);
    if (got == 0) break;
    out.append(buffer, got);
  }
  std::fclose(f);
  return out;
}

/// Fills `options.tls` when --tls was given. Returns false on a setup failure.
bool AttachTls(uvpp::http::ServerOptions* options) {
  if (g_tls_cert.empty()) return true;
  const std::string cert = ReadWholeFile(g_tls_cert);
  const std::string key = ReadWholeFile(g_tls_key);
  if (cert.empty() || key.empty()) {
    std::fprintf(stderr, "cannot read certificate or key\n");
    return false;
  }
  uvpp::TlsOptions tls_options;
  tls_options.role = uvpp::TlsRole::kServer;
  tls_options.direct_fd_io = g_tls_fd;
  int error = 0;
  auto context = uvpp::TlsContext::Create(tls_options, &error);
  if (context == nullptr) {
    std::fprintf(stderr, "tls context: %s\n", uvpp::StrError(error).c_str());
    return false;
  }
  const int rc = context->UseCertificatePem(cert, key);
  if (rc < 0) {
    std::fprintf(stderr, "use certificate: %s\n", uvpp::StrError(rc).c_str());
    return false;
  }
  options->tls = std::move(context);
  return true;
}

std::shared_ptr<uvpp::http::Server> StartServer(Loop* loop, int port,
                                               std::chrono::milliseconds idle_timeout,
                                               bool reuse_port = false) {
  // `http::Server::Listen` reaches `TcpListener::Listen`, which asks the loop for
  // `Loop::Current()` - so this only works from inside the loop thread, which is
  // exactly where a coroutine body runs.
  uvpp::http::ServerOptions server_options;
  server_options.idle_timeout = idle_timeout;
  server_options.reuse_port = reuse_port;
  if (g_gzip) {
    server_options.compression.enabled = true;
    server_options.compression.min_bytes = 1;  // measure the codec, not the gate
  }
  if (!AttachTls(&server_options)) return nullptr;
  auto listened = uvpp::http::Server::Listen(
      loop, Endpoint::LoopbackIpv4(static_cast<std::uint16_t>(port)), server_options);
  if (!listened) {
    std::fprintf(stderr, "listen: %s\n", uvpp::StrError(listened.error()).c_str());
    return nullptr;
  }
  auto server = *listened;
  for (std::int64_t i = 0; i < g_routes; ++i) {
    server->OnGet("/route" + std::to_string(i),
                  [](uvpp::http::RequestContext& ctx) -> Task<void> {
                    (void)co_await ctx.Respond(204, std::string_view());
                    co_return;
                  });
  }
  server->OnGet("/", [](uvpp::http::RequestContext& ctx) -> Task<void> {
    (void)co_await ctx.Respond(200, std::string_view(g_body));
    co_return;
  });
  return server;
}

std::shared_ptr<uvpp::http::Server> StartFileServer(Loop* loop, int port, int fd,
                                                  std::size_t length,
                                                  std::size_t min_sendfile) {
  uvpp::http::ServerOptions server_options;
  server_options.sendfile_min_bytes = min_sendfile;
  auto listened = uvpp::http::Server::Listen(
      loop, Endpoint::LoopbackIpv4(static_cast<std::uint16_t>(port)), server_options);
  if (!listened) {
    std::fprintf(stderr, "listen: %s\n", uvpp::StrError(listened.error()).c_str());
    return nullptr;
  }
  auto server = *listened;
  server->OnGet("/", [fd, length](uvpp::http::RequestContext& ctx) -> Task<void> {
    (void)co_await ctx.RespondFile(200, fd, 0, length, "text/plain");
  });
  return server;
}

Task<void> ServerFileMain(Loop* loop, int port, std::string path, std::size_t min_sendfile) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    std::fprintf(stderr, "open %s: %s\n", path.c_str(), std::strerror(errno));
    loop->Stop();
    co_return;
  }
  struct stat info {};
  if (fstat(fd, &info) != 0 || info.st_size <= 0) {
    std::fprintf(stderr, "fstat %s failed\n", path.c_str());
    ::close(fd);
    loop->Stop();
    co_return;
  }
  const auto length = static_cast<std::size_t>(info.st_size);
  auto server = StartFileServer(loop, port, fd, length, min_sendfile);
  if (server == nullptr) {
    ::close(fd);
    loop->Stop();
    co_return;
  }
  std::printf("mode=server-file listening on 127.0.0.1:%d file=%s len=%zu min_sendfile=%zu\n",
              static_cast<int>(server->local_endpoint().port()), path.c_str(), length,
              min_sendfile);
  std::fflush(stdout);
  co_await server->Serve();
}

// --- ws-echo: the WebSocket frame layer over the same HTTP server ------------
//
// The HTTP route answers a plain GET (so the listener can be checked with curl);
// `/ws` echoes every data message back verbatim. Same 64-byte payload as echo,
// so the gap between echo and ws-echo is the frame layer's cost.

/// Messages echoed, so the server can report CPU per message on exit: on a
/// single-loop server the wall clock is the client's queue, and only CPU tells
/// you whether the server itself is the ceiling.
std::atomic<std::uint64_t> g_ws_messages{0};
/// Set by SIGINT/SIGTERM; the pooled entry point waits on it instead of joining
/// the workers (a signal cannot break a blocking Join()).
std::atomic<bool> g_pool_stop{false};
/// Optional self-stop: `WS_ECHO_MSGS=N` makes the echo server stop after N
/// messages and print CPU per message. Wall-clock throughput on a shared box is
/// dominated by whatever else runs on it; CPU per message is not.
std::uint64_t g_ws_target = 0;
std::uint64_t g_ws_t0_ns = 0;

std::shared_ptr<uvpp::http::Server> StartWsServer(Loop* loop, int port,
                                                 bool reuse_port = false) {
  uvpp::http::ServerOptions server_options;
  server_options.idle_timeout = std::chrono::milliseconds(0);
  server_options.reuse_port = reuse_port;
  // WS_NO_UTF8 ablates the text-frame validation so its share of the per-message
  // cost can be measured instead of guessed.
  if (std::getenv("WS_NO_UTF8") != nullptr) {
    server_options.websocket_options.validate_utf8 = false;
  }
  if (g_ws_deflate) {
    server_options.websocket_options.deflate.enabled = true;
    server_options.websocket_options.deflate.min_bytes = 1;  // measure the codec
    server_options.websocket_options.deflate.no_context_takeover = !g_ws_takeover;
  }
  if (!AttachTls(&server_options)) return nullptr;
  auto listened = uvpp::http::Server::Listen(
      loop, Endpoint::LoopbackIpv4(static_cast<std::uint16_t>(port)), server_options);
  if (!listened) {
    std::fprintf(stderr, "listen: %s\n", uvpp::StrError(listened.error()).c_str());
    return nullptr;
  }
  auto server = *listened;
  server->OnGet("/", [](uvpp::http::RequestContext& ctx) -> Task<void> {
    (void)co_await ctx.Respond(200, std::string_view(g_body));
    co_return;
  });
  server->OnWebSocket("/ws", [](uvpp::http::RequestContext& ctx,
                                std::shared_ptr<uvpp::ws::Connection> socket) -> Task<void> {
    (void)ctx;
    // Counted locally: a global atomic per message would put a locked
    // instruction on the hot path and inflate the CPU this bench reports.
    std::uint64_t local_seen = 0;
    // `WS_ECHO_OWNED=1` keeps the allocating read path so the two can be
    // compared in the same binary; the default borrows the payload, which is
    // the zero-allocation shape this benchmark exists to measure.
    if (std::getenv("WS_ECHO_OWNED") != nullptr) {
      for (;;) {
        auto message = co_await socket->ReadMessage();
        if (!message) co_return;
        const auto opcode = (*message).opcode;
        if (opcode == uvpp::ws::Opcode::kClose) co_return;
        if (uvpp::ws::IsControl(opcode)) continue;  // ping/pong already answered
        ++local_seen;
        if (g_ws_target != 0 && (local_seen & 63) == 0) {
          const std::uint64_t seen =
              g_ws_messages.fetch_add(64, std::memory_order_relaxed) + 64;
          if (seen >= g_ws_target) {
            const double secs = (static_cast<double>(uv_hrtime() - g_ws_t0_ns)) / 1e9;
            std::printf("  server messages=%llu elapsed=%.3fs qps=%.0f\n",
                        static_cast<unsigned long long>(seen), secs,
                        secs > 0 ? static_cast<double>(seen) / secs : 0.0);
            std::fflush(stdout);
            socket->stream()->loop()->Stop();
            co_return;
          }
        }
        auto wrote = co_await socket->WriteMessageFast(opcode, (*message).payload);
        if (!wrote) co_return;
      }
    }
    for (;;) {
      auto message = co_await socket->ReadMessageView();
      if (!message) co_return;
      const auto opcode = (*message).opcode;
      if (opcode == uvpp::ws::Opcode::kClose) co_return;
      if (uvpp::ws::IsControl(opcode)) continue;  // ping/pong already answered
      ++local_seen;
      if (g_ws_target != 0 && (local_seen & 63) == 0) {
        const std::uint64_t seen =
            g_ws_messages.fetch_add(64, std::memory_order_relaxed) + 64;
        if (seen >= g_ws_target) {
          const double secs = (static_cast<double>(uv_hrtime() - g_ws_t0_ns)) / 1e9;
          std::printf("  server messages=%llu elapsed=%.3fs qps=%.0f\n",
                      static_cast<unsigned long long>(seen), secs,
                      secs > 0 ? static_cast<double>(seen) / secs : 0.0);
          uvpp::ws::detail::ProfDump();
          std::fflush(stdout);
          socket->stream()->loop()->Stop();
          co_return;
        }
      }
      auto wrote = co_await socket->WriteMessageFast(*message);
      if (!wrote) co_return;
    }
  });
  return server;
}

Task<void> WsServerMain(Loop* loop, int port, bool reuse_port = false) {
  if (const char* target = std::getenv("WS_ECHO_MSGS"); target != nullptr && target[0] != '\0') {
    g_ws_target = std::strtoull(target, nullptr, 10);
    g_ws_t0_ns = uv_hrtime();
  }
  auto server = StartWsServer(loop, port, reuse_port);
  if (server == nullptr) {
    loop->Stop();
    co_return;
  }
  std::printf("mode=ws-echo listening on 127.0.0.1:%d path=/ws\n",
              static_cast<int>(server->local_endpoint().port()));
  std::fflush(stdout);
  co_await server->Serve();
}

Task<void> ServerMain(Loop* loop, int port, bool reuse_port = false) {
  auto server =
      StartServer(loop, port, std::chrono::milliseconds(g_idle_timeout_ms), reuse_port);
  if (server == nullptr) {
    loop->Stop();
    co_return;
  }
  std::printf("mode=server listening on 127.0.0.1:%d body=%zu\n",
              static_cast<int>(server->local_endpoint().port()), g_body.size());
  std::fflush(stdout);
  co_await server->Serve();
}


// --- multi-worker: N loops, N listeners, one port (SO_REUSEPORT) ------------
//
// One `uv_loop_t` is single threaded, so the only way past one core is one loop
// per core. With `SO_REUSEPORT` each worker binds its own socket to the same
// endpoint and the kernel spreads the connections; no handle ever crosses a loop
// boundary, so nothing needs a lock and nothing migrates. This is the shape
// nginx (`worker_processes N` + `reuseport`) and uWebSockets (one process per
// core) both use, and it is what the multi-worker numbers in `docs/BENCH-E2E.md`
// are measured with.
//
//     uvpp_bench_io_path --mode server --port 18080 --workers 2
//     uvpp_bench_io_path --mode ws-echo --port 18080 --workers 2
int RunPooled(int workers, const std::string& mode, int port) {
  uvpp::LoopPool::Options pool_options;
  pool_options.workers = static_cast<std::size_t>(workers);
  pool_options.name_prefix = "uvpp-bench";
  int rc = 0;
  auto pool = uvpp::LoopPool::Create(pool_options, &rc);
  if (pool == nullptr) {
    std::fprintf(stderr, "pool create: %s\n", uvpp::StrError(rc).c_str());
    return 1;
  }
  if ((rc = pool->Start()) != 0) {
    std::fprintf(stderr, "pool start: %s\n", uvpp::StrError(rc).c_str());
    return 1;
  }
  for (std::size_t i = 0; i < pool->size(); ++i) {
    Loop* worker = pool->At(i);
    const bool ok = pool->RunInLoopSync(i, [worker, mode, port]() {
      if (mode == "ws-echo") {
        UVPP_GO(worker, WsServerMain(worker, port, true));
      } else {
        UVPP_GO(worker, ServerMain(worker, port, true));
      }
    });
    if (!ok) {
      std::fprintf(stderr, "worker %zu: could not start\n", i);
      pool->Stop();
      pool->Join();
      return 1;
    }
  }
  // Sleep rather than Join(): a signal must be able to break the wait, and Join()
  // on the main thread would block until every worker leaves Run() anyway.
  while (!g_pool_stop.load(std::memory_order_relaxed)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  pool->Stop();
  pool->Join();
  return 0;
}

// --- echo: the transport alone, no HTTP parsing in the way -------------------
//
// Same shape as the http mode, but the payload is a fixed 64 bytes and the
// server simply hands back what it read. The difference between the two numbers
// is what the HTTP layer costs per request.

constexpr std::size_t kEchoPayload = 64;

Task<void> EchoSession(std::shared_ptr<uvpp::Stream> stream) {
  for (;;) {
    auto chunk = co_await stream->Read();
    if (!chunk) co_return;
    auto wrote = co_await stream->Write(*chunk);
    if (!wrote) co_return;
  }
}

Task<void> EchoAcceptLoop(std::shared_ptr<uvpp::Listener> listener) {
  for (;;) {
    auto accepted = co_await listener->Accept();
    if (!accepted) co_return;
    UVPP_GO(Loop::Current(), EchoSession(*accepted));
  }
}

// --- echo-file: the reply is a file moved by the kernel's zero-copy path ------
//
// Same wire shape as echo, but the payload comes from a file descriptor instead
// of a user-memory buffer, so the socket takes page-cache bytes straight from the
// kernel (`uv_fs_sendfile`). This exists to answer one question with numbers: at
// which response size does zero-copy beat `writev` from user memory? It does not
// on small bodies - `uv_fs_sendfile` runs on libuv's thread pool, so it pays a
// cross-thread hop that a 1 KB writev never does.

// The `writev` baseline for the same wire shape: reply with a fixed-size buffer
// held in this process, so the socket has to copy it out of user memory. Same
// request/reply sizes as echo-file, only the source of the bytes differs.
/// How the reply leaves the process. `Vectored` is the library path
/// (`uv_try_write`, one iovec, no copy). `Sendmsg` is the same syscall issued
/// directly, to price libuv's wrapper. `ZeroCopy` adds MSG_ZEROCOPY, which only
/// pays off when the buffer is big enough that the copy it skips dominates the
/// page pinning it costs.
enum class SendMode { Vectored, Sendmsg, ZeroCopy };

Task<void> EchoBufferSession(std::shared_ptr<uvpp::Stream> stream, std::size_t payload_size,
                            SendMode mode) {
  const std::string reply(payload_size, 'r');
  int fd = -1;
  if (mode != SendMode::Vectored) {
    fd = stream->NativeFd();
    if (fd < 0) {
      std::fprintf(stderr, "sendmode: no native fd\n");
      co_return;
    }
    if (mode == SendMode::ZeroCopy) {
      int one = 1;
      if (setsockopt(fd, SOL_SOCKET, SO_ZEROCOPY, &one, sizeof(one)) != 0) {
        std::fprintf(stderr, "sendmode: SO_ZEROCOPY: %s\n", std::strerror(errno));
        co_return;
      }
    }
  }
  for (;;) {
    auto chunk = co_await stream->Read();
    if (!chunk) co_return;
    if (mode == SendMode::Vectored) {
      auto wrote = co_await uvpp::WriteTo(stream.get(), reply);
      if (!wrote) co_return;
      continue;
    }
    std::size_t offset = 0;
    while (offset < reply.size()) {
      iovec iov{const_cast<char*>(reply.data() + offset), reply.size() - offset};
      msghdr msg{};
      msg.msg_iov = &iov;
      msg.msg_iovlen = 1;
      const int flags = MSG_DONTWAIT | MSG_NOSIGNAL |
                        (mode == SendMode::ZeroCopy ? MSG_ZEROCOPY : 0);
      const ssize_t sent = ::sendmsg(fd, &msg, flags);
      if (sent > 0) {
        offset += static_cast<std::size_t>(sent);
        if (mode == SendMode::ZeroCopy) {
          // Drain the completion queue: an undrained queue stops accepting new
          // zero-copy requests, which would silently turn this into a test of
          // ENOBUFS handling instead of the send path.
          char control[512];
          while (::recv(fd, control, sizeof(control), MSG_ERRQUEUE | MSG_DONTWAIT) > 0) {
          }
        }
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK || sent == 0) {
        // Socket buffer full: hand the remainder to the library, which parks the
        // coroutine on writability. Rare enough on loopback not to pollute the
        // measurement, and it keeps the two sides from deadlocking.
        auto wrote = co_await uvpp::WriteTo(
            stream.get(), std::string_view(reply.data() + offset, reply.size() - offset));
        if (!wrote) co_return;
        break;
      }
      std::fprintf(stderr, "sendmsg: %s\n", std::strerror(errno));
      co_return;
    }
  }
}

Task<void> EchoBufferAcceptLoop(std::shared_ptr<uvpp::Listener> listener,
                                std::size_t payload_size, SendMode mode) {
  for (;;) {
    auto accepted = co_await listener->Accept();
    if (!accepted) co_return;
    UVPP_GO(Loop::Current(), EchoBufferSession(*accepted, payload_size, mode));
  }
}

Task<void> EchoBufferServerMain(Loop* loop, int port, std::size_t payload_size, SendMode mode) {
  auto listened =
      uvpp::TcpListener::Listen(Endpoint::LoopbackIpv4(static_cast<std::uint16_t>(port)));
  if (!listened) {
    std::fprintf(stderr, "listen: %s\n", uvpp::StrError(listened.error()).c_str());
    loop->Stop();
    co_return;
  }
  std::shared_ptr<uvpp::Listener> listener = *listened;
  std::printf("mode=echo-buffer listening on %d payload=%zu send=%s\n",
              static_cast<int>(listener->local_endpoint().port()), payload_size,
              mode == SendMode::Vectored ? "vectored"
                                          : (mode == SendMode::Sendmsg ? "sendmsg" : "zerocopy"));
  std::fflush(stdout);
  co_await EchoBufferAcceptLoop(listener, payload_size, mode);
}

Task<void> EchoFileSession(std::shared_ptr<uvpp::Stream> stream, int in_fd, std::size_t length) {
  auto* tcp = static_cast<uvpp::TcpStream*>(stream.get());
  if (tcp == nullptr) co_return;
  for (;;) {
    auto chunk = co_await stream->Read();
    if (!chunk) co_return;
    auto sent = co_await tcp->SendFile(in_fd, 0, length);
    if (!sent) {
      std::fprintf(stderr, "sendfile error: %s\n", uvpp::StrError(sent.error()).c_str());
      co_return;
    }
    if (*sent != length) {
      std::fprintf(stderr, "sendfile short: %zu/%zu\n", *sent, length);
      co_return;
    }
  }
}

Task<void> EchoFileAcceptLoop(std::shared_ptr<uvpp::Listener> listener, int in_fd,
                              std::size_t length) {
  for (;;) {
    auto accepted = co_await listener->Accept();
    if (!accepted) co_return;
    UVPP_GO(Loop::Current(), EchoFileSession(*accepted, in_fd, length));
  }
}

Task<void> EchoFileServerMain(Loop* loop, int port, std::string path, std::size_t length) {
  uv_fs_t open_req;
  const int in_fd = uv_fs_open(loop->raw(), &open_req, path.c_str(), O_RDONLY, 0, nullptr);
  uv_fs_req_cleanup(&open_req);
  if (in_fd < 0) {
    std::fprintf(stderr, "open %s: %s\n", path.c_str(), std::strerror(-in_fd));
    loop->Stop();
    co_return;
  }
  auto listened =
      uvpp::TcpListener::Listen(Endpoint::LoopbackIpv4(static_cast<std::uint16_t>(port)));
  if (!listened) {
    std::fprintf(stderr, "listen: %s\n", uvpp::StrError(listened.error()).c_str());
    loop->Stop();
    co_return;
  }
  std::shared_ptr<uvpp::Listener> listener = *listened;
  std::printf("mode=echo-file listening on %d file=%s payload=%zu\n",
              static_cast<int>(listener->local_endpoint().port()), path.c_str(), length);
  std::fflush(stdout);
  co_await EchoFileAcceptLoop(listener, in_fd, length);
}

Task<void> EchoServerMain(Loop* loop, int port) {
  auto listened = uvpp::TcpListener::Listen(Endpoint::LoopbackIpv4(static_cast<std::uint16_t>(port)));
  if (!listened) {
    std::fprintf(stderr, "listen: %s\n", uvpp::StrError(listened.error()).c_str());
    loop->Stop();
    co_return;
  }
  std::shared_ptr<uvpp::Listener> listener = *listened;
  std::printf("mode=echo-server listening on %d payload=%zu\n",
              static_cast<int>(listener->local_endpoint().port()), kEchoPayload);
  std::fflush(stdout);
  co_await EchoAcceptLoop(listener);
}

Task<void> EchoDrive(ClientStats* stats, Endpoint target, int requests, bool latency,
                     int pipeline, bool coalesce, bool bulk_read,
                     std::size_t payload_size, std::size_t request_size) {
  int error = 0;
  auto tcp = Tcp::Create(Loop::Current(), &error);
  auto stream = tcp ? TcpStream::Create(tcp) : nullptr;
  if (stream == nullptr) {
    stats->finished += static_cast<std::size_t>(requests);
    stats->errors += 1;
    if (stats->finished >= stats->total) Finish(stats);
    co_return;
  }
  auto connected = co_await uvpp::ConnectTo(tcp.get(), target);
  if (!connected) {
    stats->finished += static_cast<std::size_t>(requests);
    stats->errors += 1;
    if (stats->finished >= stats->total) Finish(stats);
    co_return;
  }
  const std::size_t send_size = request_size != 0 ? request_size : payload_size;
  const std::string payload(send_size, 'e');
  bool broken = false;
  for (int i = 0; i < requests && !broken; i += pipeline) {
    const int batch = std::min(pipeline, requests - i);
    const auto begin = latency ? std::chrono::steady_clock::now()
                               : std::chrono::steady_clock::time_point{};
    if (coalesce) {
      // One Write for the whole batch: the peer then sees batch*64 B in a single
      // segment burst and one read can drain several requests.
      const std::string burst(static_cast<std::size_t>(batch) * send_size, 'e');
      auto wrote = co_await stream->Write(burst);
      if (!wrote) {
        stats->errors += 1;
        broken = true;
      }
    } else {
      for (int k = 0; k < batch; ++k) {
        auto wrote = co_await stream->Write(payload);
        if (!wrote) {
          stats->errors += 1;
          broken = true;
          break;
        }
      }
    }
    if (bulk_read) {
      auto echoed = co_await stream->ReadExactly(static_cast<std::size_t>(batch) * payload_size);
      if (!echoed) {
        stats->errors += 1;
        broken = true;
      }
    } else {
      for (int k = 0; k < batch && !broken; ++k) {
        auto echoed = co_await stream->ReadExactly(payload_size);
        if (!echoed) {
          stats->errors += 1;
          broken = true;
          break;
        }
      }
    }
    if (broken) {
      break;
    }
    if (latency) {
      const auto end = std::chrono::steady_clock::now();
      const std::uint64_t span = static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count());
      for (int k = 0; k < batch; ++k) {
        stats->latency_ns.push_back(span);
      }
    }
    stats->finished += static_cast<std::size_t>(batch);
    if (stats->finished >= stats->total) {
      Finish(stats);
      stream->Close();
      co_return;
    }
  }
  stream->Close();
  if (stats->finished >= stats->total) Finish(stats);
}

#if defined(UVPP_BENCH_HAS_DLADDR)
/// Prints the top allocation sites as "module+offset", sorted by count.
/// Resolve with:
///   addr2line -f -C -e build/uvpp_bench_io_path <offset>
void DumpAllocSites(std::uint64_t finished) {
  struct Row {
    std::uint64_t count = 0;
    std::uint64_t bytes = 0;
    std::uintptr_t addr = 0;
  };
  std::vector<Row> rows;
  for (std::size_t i = 0; i < kSiteSlots; ++i) {
    const std::uint64_t c = g_sites[i].count.load(std::memory_order_relaxed);
    if (c == 0) continue;
    rows.push_back(
        Row{c, g_sites[i].bytes.load(std::memory_order_relaxed), g_sites[i].addr.load()});
  }
  std::sort(rows.begin(), rows.end(),
            [](const Row& a, const Row& b) { return a.count > b.count; });
  const std::size_t top = rows.size() < 24 ? rows.size() : 24;
  std::printf("  allocation sites (per request : module+offset  symbol):\n");
  for (std::size_t i = 0; i < top; ++i) {
    Dl_info info{};
    const char* module = "?";
    std::uintptr_t offset = rows[i].addr;
    const char* symbol = "";
    if (dladdr(reinterpret_cast<void*>(rows[i].addr), &info) != 0) {
      module = info.dli_fname != nullptr ? info.dli_fname : "?";
      offset = rows[i].addr - reinterpret_cast<std::uintptr_t>(info.dli_fbase);
      symbol = info.dli_sname != nullptr ? info.dli_sname : "";
    }
    std::printf("    %6.2f  %-28s +0x%-7lx %s\n",
                finished == 0 ? 0.0
                              : static_cast<double>(rows[i].count) / static_cast<double>(finished),
                module, static_cast<unsigned long>(offset), symbol);
  }
}
#endif


// --- mode task-cost ----------------------------------------------------------
//
// What does the coroutine machinery cost when no socket is involved? The echo
// number is dominated by it, so it deserves its own measurement: |--mode
// task-cost| runs one empty nested Task per iteration on a loop that never
// blocks, and reports ns per task. Anything a request does on top of this
// (allocations, cancellation state) scales from here.

Task<void> EmptyTask() { co_return; }

Task<void> NestedTasks(long count) {
  for (long i = 0; i < count; ++i) {
    co_await EmptyTask();
  }
}

int RunTaskCost(Loop* loop, const Options& options) {
  const long count = options.tasks;
  const auto begin = std::chrono::steady_clock::now();
  UVPP_GO(loop, [](Loop* l, long n) -> Task<void> {
    co_await NestedTasks(n);
    l->Stop();  // Run() returns when the loop is told to
  }(loop, count));
  loop->Run();
  const auto end = std::chrono::steady_clock::now();
  const double ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count() / double(count);
  std::printf("mode=task-cost tasks=%ld\n", count);
  std::printf("  ns/task(incl. one registry insert+erase and its promise)=%.0f\n", ns);
  return 0;
}


// --- poor man's profiler -----------------------------------------------------
//
// gprof needs -pg in every translation unit and libstdc++ is not instrumented,
// so the interesting half of the profile (malloc, string, mutex) is invisible to
// it. ITIMER_PROF + SIGPROF samples the CPU regardless of which module is
// running: the PC is bucketed, then resolved with dladdr.
//   UVPP_BENCH_PROF=1 ./uvpp_bench_io_path ... | addr2line -f -C -e <binary>
Loop* g_sig_loop = nullptr;

void BenchStopOnSignal(int) {
  if (g_sig_loop != nullptr) g_sig_loop->Stop();
}

#if defined(UVPP_BENCH_HAS_DLADDR)
constexpr std::size_t kProfSlots = 16384;
struct ProfSlot {
  std::atomic<std::uintptr_t> pc{0};
  std::atomic<std::uint64_t> hits{0};
};
ProfSlot g_prof[kProfSlots];
std::atomic<bool> g_prof_on{false};

extern "C" void ProfileTick(int, siginfo_t*, void* ctx) {
  if (!g_prof_on.load(std::memory_order_relaxed)) return;
#if defined(__x86_64__)
  auto* uc = static_cast<ucontext_t*>(ctx);
  const std::uintptr_t pc = static_cast<std::uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
#elif defined(__aarch64__)
  auto* uc = static_cast<ucontext_t*>(ctx);
  const std::uintptr_t pc = static_cast<std::uintptr_t>(uc->uc_mcontext.pc);
#else
  const std::uintptr_t pc = 0;
#endif
  if (pc == 0) return;
  std::size_t i = (pc >> 3) % kProfSlots;
  for (std::size_t probe = 0; probe < 64; ++probe, i = (i + 1) % kProfSlots) {
    std::uintptr_t expected = 0;
    if (g_prof[i].pc.compare_exchange_strong(expected, pc, std::memory_order_relaxed) ||
        expected == pc) {
      g_prof[i].hits.fetch_add(1, std::memory_order_relaxed);
      return;
    }
  }
}

void StartProfiler() {
  struct sigaction sa {};
  sa.sa_sigaction = &ProfileTick;
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGPROF, &sa, nullptr);
  itimerval timer{};
  timer.it_interval.tv_usec = 100;  // 10 kHz
  timer.it_value.tv_usec = 100;
  setitimer(ITIMER_PROF, &timer, nullptr);
  g_prof_on.store(true);
}

void StopProfiler() {
  g_prof_on.store(false);
  itimerval timer{};
  setitimer(ITIMER_PROF, &timer, nullptr);
}

void DumpProfile(std::uint64_t total) {
  struct Row { std::uint64_t hits; std::uintptr_t pc; };
  std::vector<Row> rows;
  std::uint64_t sum = 0;
  for (std::size_t i = 0; i < kProfSlots; ++i) {
    const std::uint64_t h = g_prof[i].hits.load(std::memory_order_relaxed);
    if (h == 0) continue;
    rows.push_back(Row{h, g_prof[i].pc.load()});
    sum += h;
  }
  std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.hits > b.hits; });
  const std::size_t top = rows.size() < 30 ? rows.size() : 30;
  std::printf("  profile %llu samples (per request %.2f%%):\n",
              static_cast<unsigned long long>(sum),
              total == 0 ? 0.0 : 100.0 / static_cast<double>(total));
  for (std::size_t i = 0; i < top; ++i) {
    Dl_info info{};
    const char* module = "?";
    std::uintptr_t offset = rows[i].pc;
    const char* symbol = "";
    if (dladdr(reinterpret_cast<void*>(rows[i].pc), &info) != 0) {
      module = info.dli_fname != nullptr ? info.dli_fname : "?";
      offset = rows[i].pc - reinterpret_cast<std::uintptr_t>(info.dli_fbase);
      symbol = info.dli_sname != nullptr ? info.dli_sname : "";
    }
    std::printf("    %6.2f%%  %-24s +0x%-7lx %s\n",
                100.0 * static_cast<double>(rows[i].hits) / static_cast<double>(sum), module,
                static_cast<unsigned long>(offset), symbol);
  }
}
#endif

int RunClient(Loop* loop, const Options& options, Endpoint target) {
  ClientStats stats;
  stats.loop = loop;
  stats.total = static_cast<std::size_t>(options.conns) * static_cast<std::size_t>(options.requests);
  stats.latency_ns.reserve(stats.total);

  const bool echo = options.mode == "echo-client";
  for (int i = 0; i < options.conns; ++i) {
    if (echo) {
      UVPP_GO(loop, EchoDrive(&stats, target, options.requests, options.latency,
                              options.pipeline, options.coalesce, options.bulk_read,
                              options.body, options.request_size));
    } else {
      UVPP_GO(loop, Drive(&stats, target, options.requests, options.latency));
    }
  }

  g_allocs.store(0, std::memory_order_relaxed);
  g_bytes.store(0, std::memory_order_relaxed);
  for (int b = 0; b < kBuckets; ++b) g_hist[b].store(0, std::memory_order_relaxed);
  g_counting.store(true, std::memory_order_relaxed);
#if defined(UVPP_BENCH_HAS_DLADDR)
  const char* sites_env = std::getenv("UVPP_BENCH_SITES");
  if (sites_env != nullptr && sites_env[0] == '1') {
    g_sites_on.store(true, std::memory_order_relaxed);
  }
#endif
  struct rusage before {};
  struct rusage after {};
  getrusage(RUSAGE_SELF, &before);
#if defined(UVPP_BENCH_HAS_DLADDR)
  const bool profiling = std::getenv("UVPP_BENCH_PROF") != nullptr;
  if (profiling) StartProfiler();
#endif
  stats.t0 = std::chrono::steady_clock::now();
  loop->Run();
  getrusage(RUSAGE_SELF, &after);
#if defined(UVPP_BENCH_HAS_DLADDR)
  if (profiling) StopProfiler();
#endif
  g_counting.store(false, std::memory_order_relaxed);
#if defined(UVPP_BENCH_HAS_DLADDR)
  g_sites_on.store(false, std::memory_order_relaxed);
#endif

  const std::uint64_t allocs = g_allocs.load(std::memory_order_relaxed);
  const std::uint64_t bytes = g_bytes.load(std::memory_order_relaxed);
  const double elapsed =
      std::chrono::duration_cast<std::chrono::nanoseconds>(stats.t1 - stats.t0).count() / 1e9;
  const double qps = elapsed > 0.0 ? static_cast<double>(stats.finished) / elapsed : 0.0;
  const double alloc_per_request =
      stats.finished == 0 ? 0.0 : static_cast<double>(allocs) / static_cast<double>(stats.finished);
  const double bytes_per_request =
      stats.finished == 0 ? 0.0 : static_cast<double>(bytes) / static_cast<double>(stats.finished);

  std::printf(
      "mode=client conns=%d requests=%d body=%zu\n"
      "  done=%zu errors=%zu elapsed=%.3fs qps=%.0f\n"
      "  latency p50=%.1fus p99=%.1fus\n"
      "  alloc/request=%.2f  bytes/request=%.0f\n",
      options.conns, options.requests, options.body, stats.finished, stats.errors, elapsed, qps,
      stats.latency_ns.empty() ? 0.0 : Percentile(stats.latency_ns, 50.0),
      stats.latency_ns.empty() ? 0.0 : Percentile(stats.latency_ns, 99.0), alloc_per_request,
      bytes_per_request);

  if (stats.finished > 0) {
    // CPU is the number that decides whether a loop is at its ceiling: on a
    // single-loop server the wall clock is the queue, but the CPU time per
    // request is what a faster path has to shrink.
    const auto us = [&](long a, long b) {
      return (static_cast<double>(b) - static_cast<double>(a)) / static_cast<double>(stats.finished);
    };
    const double user_us =
        us(before.ru_utime.tv_sec * 1000000L + before.ru_utime.tv_usec,
           after.ru_utime.tv_sec * 1000000L + after.ru_utime.tv_usec);
    const double sys_us =
        us(before.ru_stime.tv_sec * 1000000L + before.ru_stime.tv_usec,
           after.ru_stime.tv_sec * 1000000L + after.ru_stime.tv_usec);
    std::printf("  cpu/request user=%.2fus sys=%.2fus total=%.2fus\n", user_us, sys_us,
                user_us + sys_us);
    std::printf("  per request: minflt=%.2f nvcsw=%.2f nivcsw=%.2f\n",
                (static_cast<double>(after.ru_minflt) - static_cast<double>(before.ru_minflt)) /
                    static_cast<double>(stats.finished),
                (static_cast<double>(after.ru_nvcsw) - static_cast<double>(before.ru_nvcsw)) /
                    static_cast<double>(stats.finished),
                (static_cast<double>(after.ru_nivcsw) - static_cast<double>(before.ru_nivcsw)) /
                    static_cast<double>(stats.finished));
    std::printf("  size histogram (bytes <= edge : count/request):\n");
    for (int b = 0; b < kBuckets; ++b) {
      const std::uint64_t c = g_hist[b].load(std::memory_order_relaxed);
      if (c == 0) continue;
      std::printf("    <= %-7zu : %6.2f\n", kBucketEdge[b],
                  static_cast<double>(c) / static_cast<double>(stats.finished));
    }
  }

#if defined(UVPP_BENCH_HAS_DLADDR)
  if (profiling) DumpProfile(g_allocs.load());
  if (g_sites_on.load(std::memory_order_relaxed) || std::getenv("UVPP_BENCH_SITES") != nullptr) {
    DumpAllocSites(stats.finished);
  }
#endif

  if (options.assert_alloc_per_request >= 0 &&
      alloc_per_request > static_cast<double>(options.assert_alloc_per_request)) {
    std::fprintf(stderr, "FAIL: alloc/request %.2f exceeds the budget of %d\n", alloc_per_request,
                 options.assert_alloc_per_request);
    return 1;
  }
  return stats.errors == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  // A benchmark client must survive a peer that closes early: writing to a socket
  // the server already shut down raises SIGPIPE, and the default handler kills
  // the process, which silently truncates the run (and hides the error count).
  ::signal(SIGPIPE, SIG_IGN);
  const Options options = ParseOptions(argc, argv);
  g_body.assign(options.body, 'x');

  auto loop = Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "cannot create a loop\n");
    return 1;
  }

  if (options.mode == "echo-server") {
    UVPP_GO(loop.get(), EchoServerMain(loop.get(), options.port));
    // A server never returns on its own; SIGINT/SIGTERM stops the loop so the
    // profile and allocation counters have somewhere to land.
    g_sig_loop = loop.get();
    struct sigaction sa {};
    sa.sa_handler = &BenchStopOnSignal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
#if defined(UVPP_BENCH_HAS_DLADDR)
    const bool server_prof = std::getenv("UVPP_BENCH_PROF") != nullptr;
    g_counting.store(true, std::memory_order_relaxed);
    if (server_prof) StartProfiler();
#endif
    loop->Run();
#if defined(UVPP_BENCH_HAS_DLADDR)
    g_counting.store(false, std::memory_order_relaxed);
    if (server_prof) {
      StopProfiler();
      DumpProfile(0);
    }
    std::printf("  server allocs=%llu\n", static_cast<unsigned long long>(g_allocs.load()));
#endif
    return 0;
  }

  if ((options.mode == "ws-echo" || options.mode == "server") && options.workers > 1) {
    // Multi-worker servers do not use the single `loop` above: each worker owns
    // one loop and one listener.
    auto on_signal = [](int) { g_pool_stop.store(true, std::memory_order_relaxed); };
    struct sigaction sa_pool {};
    sa_pool.sa_handler = on_signal;
    sigemptyset(&sa_pool.sa_mask);
    sigaction(SIGINT, &sa_pool, nullptr);
    sigaction(SIGTERM, &sa_pool, nullptr);
    return RunPooled(options.workers, options.mode, options.port);
  }

  if (options.mode == "ws-echo") {
    UVPP_GO(loop.get(), WsServerMain(loop.get(), options.port));
    g_sig_loop = loop.get();
    struct sigaction sa {};
    sa.sa_handler = &BenchStopOnSignal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
#if defined(UVPP_BENCH_HAS_DLADDR)
    const bool ws_prof = std::getenv("UVPP_BENCH_PROF") != nullptr;
    g_counting.store(true, std::memory_order_relaxed);
    if (ws_prof) StartProfiler();
#endif
    struct rusage ws_before {};
    struct rusage ws_after {};
    getrusage(RUSAGE_SELF, &ws_before);
    loop->Run();
    getrusage(RUSAGE_SELF, &ws_after);
    {
      const std::uint64_t msgs = g_ws_messages.load(std::memory_order_relaxed);
      const auto delta = [](long a, long b) { return static_cast<double>(b) - static_cast<double>(a); };
      const double user_us = delta(ws_before.ru_utime.tv_sec * 1000000L + ws_before.ru_utime.tv_usec,
                                   ws_after.ru_utime.tv_sec * 1000000L + ws_after.ru_utime.tv_usec);
      const double sys_us = delta(ws_before.ru_stime.tv_sec * 1000000L + ws_before.ru_stime.tv_usec,
                                  ws_after.ru_stime.tv_sec * 1000000L + ws_after.ru_stime.tv_usec);
      const double n = msgs == 0 ? 1.0 : static_cast<double>(msgs);
      std::printf("  server messages=%llu cpu/message user=%.2fus sys=%.2fus total=%.2fus\n",
                  static_cast<unsigned long long>(msgs), user_us / n, sys_us / n,
                  (user_us + sys_us) / n);
      std::fflush(stdout);
    }
#if defined(UVPP_BENCH_HAS_DLADDR)
    g_counting.store(false, std::memory_order_relaxed);
    if (ws_prof) {
      StopProfiler();
      DumpProfile(0);
    }
    std::printf("  server allocs=%llu\n", static_cast<unsigned long long>(g_allocs.load()));
#endif
    return 0;
  }

  if (options.mode == "server") {
    UVPP_GO(loop.get(), ServerMain(loop.get(), options.port));
    loop->Run();
    return 0;
  }

  if (options.mode == "task-cost") {
    return RunTaskCost(loop.get(), options);
  }

  if (options.mode == "server-file") {
    UVPP_GO(loop.get(), ServerFileMain(loop.get(), options.port, options.file,
                                       options.min_sendfile));
    loop->Run();
    return 0;
  }

  if (options.mode == "echo-buffer") {
    SendMode mode = SendMode::Vectored;
    if (options.send_mode == "sendmsg") mode = SendMode::Sendmsg;
    else if (options.send_mode == "zerocopy") mode = SendMode::ZeroCopy;
    UVPP_GO(loop.get(), EchoBufferServerMain(loop.get(), options.port, options.body, mode));
    loop->Run();
    return 0;
  }

  if (options.mode == "echo-file") {
    UVPP_GO(loop.get(), EchoFileServerMain(loop.get(), options.port, options.file,
                                           options.body));
    loop->Run();
    return 0;
  }

  if (options.mode == "client" || options.mode == "echo-client") {
    const Endpoint target = Endpoint::LoopbackIpv4(static_cast<std::uint16_t>(options.port));
    return RunClient(loop.get(), options, target);
  }

  std::fprintf(stderr, "--mode must be server | server-file | client | echo-server | echo-client | echo-file | echo-buffer | ws-echo | task-cost\n");
  return 2;
}
