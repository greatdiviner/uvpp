// The dialer: DNS cache + Happy Eyeballs race, the Go `net.Dialer` shape.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <cstdio>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

using namespace std::chrono_literals;

namespace {

using uvpp::CancelToken;
using uvpp::DialOptions;
using uvpp::DialResult;
using uvpp::Dialer;
using uvpp::DnsCache;
using uvpp::DnsCacheOptions;
using uvpp::DnsCacheStats;
using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
using uvpp::TcpListener;

/// One connection, one line in, one line out, then close.
Task<void> EchoOnce(std::shared_ptr<Stream> stream) {
  auto line = co_await stream->ReadUntil("\n");
  if (!line) {
    co_return;
  }
  (void)co_await stream->Write(*line);
}

/// Sends a line and reads the echo, to prove the dialed stream really works.
Task<Result<std::string>> RoundTrip(std::shared_ptr<uvpp::TcpStream> stream) {
  UVPP_TRY_VOID(co_await stream->Write("ping\n"));
  auto echo = co_await stream->ReadUntil("\n");
  if (!echo) {
    co_return uvpp::Error(echo.error());
  }
  co_return *echo;
}

}  // namespace

int main() {
  auto loop = Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "cannot create a loop\n");
    return 1;
  }

  std::atomic<int> ok{0};
  uvpp::SessionSet sessions;  // outlives the accept loop below

  auto main_task = [&]() -> Task<void> {
    auto listening = TcpListener::Listen(Endpoint::LoopbackIpv4(0));
    if (!listening) {
      std::fprintf(stderr, "listen: %s\n", uvpp::StrError(listening.error()).c_str());
      co_return;
    }
    std::shared_ptr<TcpListener> server = *listening;
    const unsigned short port = server->handle()->Local().port();
    (void)uvpp::Spawn(Loop::Current(),
                     uvpp::Serve(server, sessions,
                            [](std::shared_ptr<Stream> stream) { return EchoOnce(std::move(stream)); }));
    std::printf("dialer demo: echo server on 127.0.0.1:%u\n", port);

    auto cache = DnsCache::Create(DnsCacheOptions{});
    auto dialer = Dialer::Create(cache);
    DialOptions options;
    options.connect_timeout = 2s;
    options.happy_eyeballs_delay = 50ms;
    dialer->SetOptions(options);

    // 1) numeric host: no resolver, no cache, one attempt
    auto literal = co_await dialer->Dial("127.0.0.1", port, CancelToken{});
    if (!literal) {
      std::fprintf(stderr, "dial literal: %s\n", uvpp::StrError(literal.error()).c_str());
      Loop::Current()->Stop();
      co_return;
    }
    std::printf("  numeric   : remote=%s attempts=%zu from_cache=%s\n",
                literal->remote.ToString().c_str(), literal->attempts,
                literal->from_cache ? "yes" : "no");
    bool literal_ok = false;
    auto echoed = co_await RoundTrip(literal->stream);
    if (echoed) {
      literal_ok = *echoed == "ping\n";
    }
    std::printf("  echo       : %s\n", literal_ok ? "ok" : "failed");
    literal->stream->Close();

    // 2) a name: resolve, interleave the families, race them. "localhost" usually
    //    yields both ::1 and 127.0.0.1, and the listener above is IPv4-only - so
    //    this is the case the race exists for: the first candidate loses.
    auto by_name = co_await dialer->Dial("localhost", port, CancelToken{});
    bool name_ok = false;
    if (by_name) {
      std::printf("  by name   : remote=%s attempts=%zu from_cache=%s\n",
                  by_name->remote.ToString().c_str(), by_name->attempts,
                  by_name->from_cache ? "yes" : "no");
      auto again = co_await RoundTrip(by_name->stream);
      name_ok = again && *again == "ping\n";
      by_name->stream->Close();
    } else {
      std::fprintf(stderr, "dial name: %s\n", uvpp::StrError(by_name.error()).c_str());
    }

    // 3) the same name again: answered from the cache, no resolver traffic
    auto cached = co_await dialer->Dial("localhost", port, CancelToken{});
    bool cache_ok = false;
    if (cached) {
      cache_ok = cached->from_cache;
      std::printf("  cached    : remote=%s attempts=%zu from_cache=%s\n",
                  cached->remote.ToString().c_str(), cached->attempts,
                  cached->from_cache ? "yes" : "no");
      cached->stream->Close();
    }

    const DnsCacheStats stats = cache->Snapshot();
    std::printf("  dns cache : hits=%zu misses=%zu entries=%zu\n", stats.hits, stats.misses,
                cache->size());

    ok.store(literal_ok && name_ok && cache_ok ? 1 : 0);
    Loop::Current()->Stop();
  };
  (void)uvpp::Spawn(loop.get(), main_task());
  loop->Run();
  std::printf("%s\n", ok.load() == 1 ? "done" : "failed");
  return ok.load() == 1 ? 0 : 1;
}
