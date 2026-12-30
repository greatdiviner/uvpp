// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <uvpp/core/cancel.h>
#include <uvpp/platform/dns.h>
#include <uvpp/core/endpoint.h>
#include <uvpp/core/export.h>
#include <uvpp/platform/resolve.h>
#include <uvpp/core/result.h>
#include <uvpp/core/stream.h>
#include <uvpp/core/task.h>
#include <uvpp/transport/tcp.h>
#include <uvpp/transport/tcp_stream.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace uvpp {

#if defined(UVPP_HAS_DNS)

/// How a dial decides when to give up and how to spread its attempts.
struct UVPP_API DialOptions {
  /// Per attempt. A connect() that hangs is the common failure on a broken
  /// network, and it never resolves by itself, so every attempt carries its own
  /// deadline instead of relying on the whole dial timing out.
  std::chrono::milliseconds connect_timeout{10'000};
  /// RFC 8305's "Connection Attempt Delay". Attempt k starts k * delay after the
  /// race begins; 0 starts them all at once.
  std::chrono::milliseconds happy_eyeballs_delay{250};
  /// Address families to consider. Both off is a usage error.
  bool ipv4 = true;
  bool ipv6 = true;
  /// Ignore whatever the cache holds for this dial (a retry after a network
  /// change wants the fresh answer, not the one from before the move).
  bool bypass_cache = false;
};

struct UVPP_API DialResult {
  std::shared_ptr<TcpStream> stream;
  /// The endpoint that actually won the race.
  Endpoint remote;
  bool from_cache = false;
  /// How many attempts were started (not how many failed).
  std::size_t attempts = 0;
  /// Resolver phase duration (0 for numeric literals / cached-only dials).
  std::chrono::microseconds dns_time{0};
  /// Connect race duration (from first attempt to winner).
  std::chrono::microseconds connect_time{0};
};

/// Races connections to |candidates| in order, starting one every
/// `happy_eyeballs_delay` until one succeeds (RFC 8305 in shape: staggered
/// attempts, first success wins, everything else is cancelled).
///
/// Why a race and not "try the first, then the next": with a broken IPv6 route
/// the first candidate burns the whole connect timeout before the second one is
/// even tried, so the dial takes seconds where it could take 250 ms. Racing also
/// survives the mirror case (a listener bound to IPv4 only).
///
/// The returned stream is a normal TcpStream; the losers close their own sockets
/// as soon as they observe the cancellation. On failure the error of the last
/// attempt that completed is reported (UV_ECONNREFUSED when nothing reported).
UVPP_API Task<Result<DialResult>> ConnectAny(std::vector<Endpoint> candidates, DialOptions options,
                                             CancelToken token = {});

/// Turns resolved addresses into endpoints, keeping only the requested families
/// and filling in |default_port| when the answer has none.
UVPP_API std::vector<Endpoint> EndpointsFromAddresses(const std::vector<Address>& addresses,
                                                      unsigned short default_port = 0,
                                                      int wanted_family = AF_UNSPEC);

/// The Go `net.Dialer` shape: resolve (through a cache), order the answers by
/// RFC 8305, race them, hand back a connected TcpStream.
///
///     auto dialer = uvpp::Dialer::Create();          // shares the process cache
///     auto conn = co_await dialer->Dial("example.com", 443, token);
///     if (!conn) log(uvpp::StrError(conn.error()));
///
/// Numeric hosts skip DNS entirely, so `Dial("127.0.0.1", 8080)` costs one
/// connect and no resolver traffic.
///
/// Threading: a Dialer is a loop-thread object (it keeps one Resolver per loop);
/// the same instance may be used for any number of dials on that loop.
class UVPP_API Dialer {
 public:
  static std::shared_ptr<Dialer> Create(std::shared_ptr<DnsCache> cache = nullptr,
                                        int* error = nullptr);

  Dialer(const Dialer&) = delete;
  Dialer& operator=(const Dialer&) = delete;

  DialOptions options() const noexcept { return options_; }
  void SetOptions(DialOptions options) noexcept { options_ = options; }

  /// Null means "no cache at all"; Create() installs DnsCache::Default().
  std::shared_ptr<DnsCache> cache() const noexcept { return cache_; }
  void SetCache(std::shared_ptr<DnsCache> cache) { cache_ = std::move(cache); }

  /// Resolve |host| and connect. |host| may be a name or a numeric literal.
  Task<Result<DialResult>> Dial(std::string host, unsigned short port, CancelToken token = {});

  /// Connect to an already-resolved endpoint: no DNS, one attempt.
  Task<Result<DialResult>> DialEndpoint(Endpoint endpoint, CancelToken token = {});

 private:
  Dialer(std::shared_ptr<DnsCache> cache, int* error);

  std::shared_ptr<Resolver> ResolverFor(Loop* loop, int* error);

  std::shared_ptr<DnsCache> cache_;
  DialOptions options_;
  std::vector<std::pair<Loop*, std::shared_ptr<Resolver>>> resolvers_;
};

#endif  // UVPP_HAS_DNS

}  // namespace uvpp
