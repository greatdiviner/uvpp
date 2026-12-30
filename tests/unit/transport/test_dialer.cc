// Tests for the dialer: the DNS cache, address ordering, and the Happy Eyeballs
// race.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Address;
using uvpp::CancelSource;
using uvpp::CancelToken;
using uvpp::ConnectAny;
using uvpp::DialOptions;
using uvpp::DialResult;
using uvpp::Dialer;
using uvpp::DnsCache;
using uvpp::DnsCacheOptions;
using uvpp::DnsCacheStats;
using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::SessionSet;
using uvpp::Stream;
using uvpp::Task;
using uvpp::TcpListener;
using uvpp::TcpStream;

/// An ephemeral port on loopback that nothing listens on: connecting to it gets a
/// refusal immediately, which is what makes "this candidate is dead" deterministic.
unsigned short ClosedPort(LoopThread& thread) {
  unsigned short port = 0;
  // A listener has to be created on the loop thread, so does its port lookup.
  thread.RunInLoopSync([&port]() {
    auto listener = TcpListener::Listen(Endpoint::LoopbackIpv4(0));
    if (!listener) {
      return;
    }
    port = (*listener)->handle()->Local().port();
    (*listener)->Close();
  });
  return port;
}

Task<void> EchoLine(std::shared_ptr<Stream> stream) {
  auto line = co_await stream->ReadUntil("\n");
  if (!line) {
    co_return;
  }
  (void)co_await stream->Write(*line);
}

struct DialOutcome {
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  DialResult result{};
};

Task<void> RunDial(Dialer* dialer, std::string host, unsigned short port, DialOutcome* out) {
  auto dialed = co_await dialer->Dial(std::move(host), port, CancelToken{});
  if (!dialed) {
    out->status.store(dialed.error());
    out->done.store(1);
    co_return;
  }
  out->result = std::move(*dialed);
  out->status.store(0);
  out->done.store(1);
}

struct RaceOutcome {
  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  DialResult result{};
  std::chrono::milliseconds elapsed{0};
};

Task<void> RunRace(std::vector<Endpoint> candidates, DialOptions options, RaceOutcome* out) {
  const auto started = std::chrono::steady_clock::now();
  auto raced = co_await ConnectAny(std::move(candidates), options, CancelToken{});
  out->elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);
  if (!raced) {
    out->status.store(raced.error());
    out->done.store(1);
    co_return;
  }
  out->result = std::move(*raced);
  out->status.store(0);
  out->done.store(1);
}

Task<void> RunCancelledDial(Dialer* dialer, std::string host, unsigned short port,
                            CancelToken token, std::atomic<int>* status,
                            std::atomic<int>* done) {
  auto dialed = co_await dialer->Dial(std::move(host), port, std::move(token));
  status->store(dialed ? 0 : dialed.error());
  done->store(1);
}

}  // namespace

UVPP_TEST(dialer, dns_cache_hits_expires_and_trims) {
  DnsCacheOptions options;
  options.ttl = 80ms;
  auto cache = DnsCache::Create(options);
  CHECK_TRUE(cache != nullptr);

  std::vector<Address> addresses;
  Address address;
  address.family = AF_INET;
  address.ip = "127.0.0.1";
  address.port = 8080;
  addresses.push_back(address);
  cache->Store("example.com", "8080", AF_UNSPEC, addresses);

  std::vector<Address> found;
  bool negative = true;
  CHECK_TRUE(cache->Lookup("example.com", "8080", AF_UNSPEC, &found, &negative));
  CHECK_FALSE(negative);
  CHECK_EQ(found.size(), std::size_t{1});
  CHECK_EQ(found[0].port, static_cast<unsigned short>(8080));

  // A different key must not be served the same answer.
  CHECK_FALSE(cache->Lookup("example.com", "443", AF_UNSPEC, &found, &negative));

  std::this_thread::sleep_for(120ms);
  CHECK_FALSE(cache->Lookup("example.com", "8080", AF_UNSPEC, &found, &negative));

  const DnsCacheStats stats = cache->Snapshot();
  CHECK_EQ(stats.hits, std::size_t{1});
  CHECK_EQ(stats.expired, std::size_t{1});
  CHECK_EQ(stats.misses, std::size_t{2});  // one wrong key, one expired entry
}

UVPP_TEST(dialer, dns_cache_negative_entries_and_invalidation) {
  DnsCacheOptions options;
  options.negative_ttl = 5s;
  auto cache = DnsCache::Create(options);

  cache->StoreNegative("no-such-name.invalid", "80", AF_UNSPEC);
  std::vector<Address> found;
  bool negative = false;
  CHECK_TRUE(cache->Lookup("no-such-name.invalid", "80", AF_UNSPEC, &found, &negative));
  CHECK_TRUE(negative);
  CHECK_TRUE(found.empty());
  CHECK_EQ(cache->Snapshot().negative_hits, std::size_t{1});

  // Invalidate drops every service/family variant of the host, and nothing else.
  cache->Store("keep.example", "80", AF_UNSPEC, {Address{AF_INET, SOCK_STREAM, IPPROTO_TCP, "10.0.0.1", 80}});
  CHECK_EQ(cache->Invalidate("no-such-name.invalid"), std::size_t{1});
  CHECK_EQ(cache->size(), std::size_t{1});
  CHECK_TRUE(cache->Lookup("keep.example", "80", AF_UNSPEC, &found, &negative));
}

UVPP_TEST(dialer, endpoints_from_addresses_fills_ports_and_filters_families) {
  Address v4;
  v4.family = AF_INET;
  v4.ip = "127.0.0.1";
  Address v6;
  v6.family = AF_INET6;
  v6.ip = "::1";

  auto both = uvpp::EndpointsFromAddresses({v4, v6}, 8080, AF_UNSPEC);
  CHECK_EQ(both.size(), std::size_t{2});
  CHECK_EQ(both[0].port(), static_cast<unsigned short>(8080));
  CHECK_EQ(both[1].family(), AF_INET6);

  auto only_v4 = uvpp::EndpointsFromAddresses({v4, v6}, 9090, AF_INET);
  CHECK_EQ(only_v4.size(), std::size_t{1});
  CHECK_EQ(only_v4[0].port(), static_cast<unsigned short>(9090));

  auto only_v6 = uvpp::EndpointsFromAddresses({v4, v6}, 1, AF_INET6);
  CHECK_EQ(only_v6.size(), std::size_t{1});
  CHECK_EQ(only_v6[0].family(), AF_INET6);

  // An answer that already carries a port keeps it.
  v4.port = 5555;
  auto kept = uvpp::EndpointsFromAddresses({v4}, 8080, AF_UNSPEC);
  CHECK_EQ(kept[0].port(), static_cast<unsigned short>(5555));
}

UVPP_TEST(dialer, numeric_host_skips_the_resolver_entirely) {
  LoopThread thread("uvpp.dialer.numeric");
  CHECK_EQ(thread.Start(), 0);

  SessionSet sessions;
  std::shared_ptr<TcpListener> listener;
  unsigned short port = 0;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::LoopbackIpv4(0));
    if (!created) {
      return;
    }
    listener = *created;
    port = listener->handle()->Local().port();
    UVPP_GO(thread.loop(), uvpp::Serve(listener, sessions,
                                       [](std::shared_ptr<Stream> stream) {
                                         return EchoLine(std::move(stream));
                                       }));
  }));
  CHECK_TRUE(listener != nullptr);

  auto cache = DnsCache::Create(DnsCacheOptions{});
  auto dialer = Dialer::Create(cache);
  DialOptions options;
  options.connect_timeout = 2s;
  dialer->SetOptions(options);

  DialOutcome out;
  UVPP_GO(thread.loop(), RunDial(dialer.get(), "127.0.0.1", port, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 5s));
  CHECK_EQ(out.status.load(), 0);
  CHECK_EQ(out.result.attempts, std::size_t{1});
  CHECK_FALSE(out.result.from_cache);
  CHECK_EQ(out.result.remote.port(), port);
  // No resolver, no cache traffic: a literal address has nothing to look up.
  CHECK_EQ(cache->size(), std::size_t{0});
  CHECK_EQ(cache->Snapshot().misses, std::size_t{0});

  thread.Stop();
  thread.Join();
}

UVPP_TEST(dialer, resolves_a_name_then_serves_the_second_dial_from_cache) {
  LoopThread thread("uvpp.dialer.cache");
  CHECK_EQ(thread.Start(), 0);

  SessionSet sessions;
  std::shared_ptr<TcpListener> listener;
  unsigned short port = 0;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::LoopbackIpv4(0));
    if (!created) {
      return;
    }
    listener = *created;
    port = listener->handle()->Local().port();
    UVPP_GO(thread.loop(), uvpp::Serve(listener, sessions,
                                       [](std::shared_ptr<Stream> stream) {
                                         return EchoLine(std::move(stream));
                                       }));
  }));
  CHECK_TRUE(listener != nullptr);

  auto cache = DnsCache::Create(DnsCacheOptions{});
  auto dialer = Dialer::Create(cache);
  DialOptions options;
  options.connect_timeout = 2s;
  options.happy_eyeballs_delay = 50ms;
  dialer->SetOptions(options);

  DialOutcome first;
  UVPP_GO(thread.loop(), RunDial(dialer.get(), "localhost", port, &first));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return first.done.load() == 1; }, 10s));
  CHECK_EQ(first.status.load(), 0);
  CHECK_FALSE(first.result.from_cache);
  CHECK_TRUE(first.result.stream != nullptr);

  DialOutcome second;
  UVPP_GO(thread.loop(), RunDial(dialer.get(), "localhost", port, &second));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second.done.load() == 1; }, 10s));
  CHECK_EQ(second.status.load(), 0);
  CHECK_TRUE(second.result.from_cache);
  CHECK_TRUE(cache->Snapshot().hits >= std::size_t{1});

  // The same Dialer must be reusable: one resolver per loop, kept across dials.
  CHECK_EQ(cache->size(), std::size_t{1});

  first.result.stream->Close();
  second.result.stream->Close();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(dialer, connect_any_reports_the_last_error_when_every_candidate_fails) {
  LoopThread thread("uvpp.dialer.refused");
  CHECK_EQ(thread.Start(), 0);

  const unsigned short dead = ClosedPort(thread);
  CHECK_TRUE(dead != 0);

  DialOptions options;
  options.connect_timeout = 1s;
  options.happy_eyeballs_delay = 20ms;

  RaceOutcome out;
  std::vector<Endpoint> candidates{Endpoint::LoopbackIpv4(dead), Endpoint::LoopbackIpv4(dead)};
  UVPP_GO(thread.loop(), RunRace(std::move(candidates), options, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.status.load(), static_cast<int>(UV_ECONNREFUSED));
  CHECK_TRUE(out.result.stream == nullptr);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(dialer, happy_eyeballs_wins_with_the_live_candidate) {
  LoopThread thread("uvpp.dialer.race");
  CHECK_EQ(thread.Start(), 0);

  SessionSet sessions;
  std::shared_ptr<TcpListener> listener;
  unsigned short live = 0;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    auto created = TcpListener::Listen(Endpoint::LoopbackIpv4(0));
    if (!created) {
      return;
    }
    listener = *created;
    live = listener->handle()->Local().port();
    UVPP_GO(thread.loop(), uvpp::Serve(listener, sessions,
                                       [](std::shared_ptr<Stream> stream) {
                                         return EchoLine(std::move(stream));
                                       }));
  }));
  CHECK_TRUE(listener != nullptr);

  const unsigned short dead = ClosedPort(thread);
  CHECK_TRUE(dead != 0);

  DialOptions options;
  options.connect_timeout = 2s;
  options.happy_eyeballs_delay = 30ms;

  RaceOutcome out;
  std::vector<Endpoint> candidates{Endpoint::LoopbackIpv4(dead), Endpoint::LoopbackIpv4(live)};
  UVPP_GO(thread.loop(), RunRace(std::move(candidates), options, &out));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return out.done.load() == 1; }, 10s));
  CHECK_EQ(out.status.load(), 0);
  CHECK_TRUE(out.result.stream != nullptr);
  CHECK_EQ(out.result.remote.port(), live);
  CHECK_EQ(out.result.attempts, std::size_t{2});  // both candidates were started
  // The dead one is refused at once, the second is staggered by 30 ms: the whole
  // race must finish far below the connect timeout.
  CHECK_TRUE(out.elapsed < 1500ms);

  out.result.stream->Close();
  thread.Stop();
  thread.Join();
}

UVPP_TEST(dialer, a_cancelled_token_fails_the_dial_fast) {
  LoopThread thread("uvpp.dialer.cancel");
  CHECK_EQ(thread.Start(), 0);

  auto dialer = Dialer::Create(DnsCache::Create(DnsCacheOptions{}));
  auto source = std::make_shared<CancelSource>(thread.loop());
  source->Cancel();

  std::atomic<int> status{-1};
  std::atomic<int> done{0};
  const unsigned short dead = ClosedPort(thread);
  CHECK_TRUE(dead != 0);
  UVPP_GO(thread.loop(), RunCancelledDial(dialer.get(), "127.0.0.1", dead, source->Token(), &status,
                                          &done));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.load() == 1; }, 5s));
  CHECK_EQ(status.load(), static_cast<int>(UV_ECANCELED));

  thread.Stop();
  thread.Join();
}
