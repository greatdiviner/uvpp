// uvpp - a small RAII / smart-pointer C++ wrapper around libuv.
//
// SPDX-License-Identifier: MIT

#include "uvpp/transport/dialer.h"

#include <algorithm>
#include <chrono>
#include <utility>

#include "uvpp/core/coro_io.h"
#include "uvpp/core/go.h"
#include "uvpp/core/loop.h"
#include "uvpp/core/stream.h"

namespace uvpp {

#if defined(UVPP_HAS_DNS)

namespace {

/// Shared state of one race. Loop-thread only, like every coroutine here.
struct Race {
  std::shared_ptr<detail::ParkNode> waiter;  ///< the orchestrator, when parked
  std::shared_ptr<CancelSource> cancel;      ///< cancelled when someone wins
  std::shared_ptr<TcpStream> winner;
  Endpoint winner_remote;
  int last_error = 0;
  std::size_t pending = 0;
  std::size_t started = 0;
};

void Notify(Race* race) {
  if (!race->waiter) {
    return;
  }
  auto node = std::move(race->waiter);
  race->waiter.reset();
  if (node->done) {
    return;
  }
  node->Finish(0);
  node->Wake();
}

/// Every exit path of an attempt goes through this, including the one where the
/// frame is destroyed by loop teardown: an attempt that never reports would leave
/// the orchestrator parked forever.
struct AttemptScope {
  Race* race;
  ~AttemptScope() {
    if (race->pending > 0) {
      --race->pending;
    }
    if (race->pending == 0) {
      Notify(race);
    }
  }
};

/// One candidate. Rules:
///   - wait index * delay first (RFC 8305 stagger), giving up early if someone won
///   - connect under its own deadline, which is also a child of the race token
///   - the first success wins and cancels the rest; anything that loses closes its
///     own socket immediately instead of waiting for the deadline
Task<void> Attempt(std::shared_ptr<Race> race, Endpoint endpoint, std::size_t index,
                   DialOptions options, CancelToken race_token) {
  AttemptScope scope{race.get()};

  if (index > 0 && options.happy_eyeballs_delay.count() > 0) {
    const auto delay = options.happy_eyeballs_delay * static_cast<std::int64_t>(index);
    SleepAwaiter sleeper(delay, race_token);
    auto slept = co_await sleeper;
    if (!slept) {
      co_return;
    }
  }
  if (race->winner) {
    co_return;
  }

  Loop* loop = Loop::Current();
  if (loop == nullptr) {
    co_return;
  }
  int create_error = 0;
  auto socket = Tcp::Create(loop, &create_error);
  if (!socket) {
    if (create_error != 0 && create_error != UV_ECANCELED) {
      race->last_error = create_error;
    }
    co_return;
  }
  auto stream = TcpStream::Create(socket);

  // Two sources of truth for "stop": the race (someone won / caller gave up) and
  // this attempt's own budget. A Deadline parented on the race token collapses
  // them into one token without a second timer per source.
  Deadline deadline(loop, options.connect_timeout, race_token);
  TcpConnectAwaiter awaiter = ConnectTo(socket.get(), endpoint, deadline.Token());
  auto connected = co_await awaiter;
  if (!connected) {
    if (connected.error() != UV_ECANCELED) {
      race->last_error = connected.error();
    }
    stream->Close();
    co_return;
  }
  if (race->winner) {
    stream->Close();
    co_return;
  }
  race->winner = std::move(stream);
  race->winner_remote = endpoint;
  if (race->cancel) {
    race->cancel->Cancel();  // the losers are already doomed; do not wait for them
  }
  Notify(race.get());
}

/// Parks the orchestrator until the race has news: a winner, or the last attempt
/// gave up. Cancellation arrives through the caller's token.
class RaceAwaiter {
 public:
  RaceAwaiter(std::shared_ptr<Race> race, CancelToken token)
      : race_(std::move(race)), token_(std::move(token)) {}

  RaceAwaiter(const RaceAwaiter&) = delete;
  RaceAwaiter& operator=(const RaceAwaiter&) = delete;

  ~RaceAwaiter() {
    hook_.Reset();
    if (!node_) {
      return;
    }
    // The orchestrator frame can be destroyed while parked (loop teardown): drop
    // the handle so a late attempt cannot resume freed memory.
    if (!node_->done) {
      node_->done = true;
      node_->error = UV_ECANCELED;
    }
    node_->waiter.handle = {};
    if (race_ && race_->waiter == node_) {
      race_->waiter.reset();
    }
  }

  void OnLoop(Loop* loop) noexcept { loop_ = loop; }
  void OnToken(CancelToken token) noexcept {
    if (!token_.valid()) {
      token_ = std::move(token);
    }
  }

  bool await_ready() const noexcept {
    return race_ == nullptr || token_.cancelled() || race_->winner != nullptr ||
           race_->pending == 0;
  }

  bool await_suspend(std::coroutine_handle<> handle) {
    if (race_ == nullptr || race_->winner != nullptr || race_->pending == 0 ||
        token_.cancelled()) {
      return false;
    }
    auto node = std::make_shared<detail::ParkNode>();
    node->waiter.Park(handle, loop_);
    race_->waiter = node;
    node_ = node;
    if (token_.valid()) {
      hook_ = detail::HookRegistration(token_.state(), [node]() {
        if (node->done) {
          return;
        }
        node->Finish(UV_ECANCELED);
        node->Wake();
      });
    }
    return true;
  }

  Result<void> await_resume() const noexcept {
    if (race_ && race_->winner) {
      return Result<void>{};
    }
    if (token_.cancelled() || (node_ && node_->error == UV_ECANCELED)) {
      return Error(UV_ECANCELED);
    }
    if (race_ && race_->pending == 0) {
      return Error(race_->last_error != 0 ? race_->last_error : UV_ECONNREFUSED);
    }
    return Error(UV_ECANCELED);
  }

 private:
  std::shared_ptr<Race> race_;
  CancelToken token_;
  Loop* loop_ = nullptr;
  std::shared_ptr<detail::ParkNode> node_;
  detail::HookRegistration hook_;
};

/// RFC 8305 ordering: interleave the two families, starting with the preferred
/// one, so the stagger walks families instead of draining one of them first.
std::vector<Endpoint> OrderForHappyEyeballs(std::vector<Endpoint> candidates,
                                            const DialOptions& options) {
  std::vector<Endpoint> v6;
  std::vector<Endpoint> v4;
  for (auto& endpoint : candidates) {
    if (endpoint.family() == AF_INET6) {
      v6.push_back(endpoint);
    } else {
      v4.push_back(endpoint);
    }
  }
  if (v6.empty() || v4.empty()) {
    return candidates;  // single family: the resolver's order is already right
  }
  std::vector<Endpoint> ordered;
  ordered.reserve(candidates.size());
  std::size_t i4 = 0;
  std::size_t i6 = 0;
  bool take_v6 = options.ipv6;
  while (i4 < v4.size() || i6 < v6.size()) {
    if ((take_v6 && i6 < v6.size()) || i4 >= v4.size()) {
      ordered.push_back(v6[i6++]);
    } else {
      ordered.push_back(v4[i4++]);
    }
    take_v6 = !take_v6;
  }
  return ordered;
}

}  // namespace

Task<Result<DialResult>> ConnectAny(std::vector<Endpoint> candidates, DialOptions options,
                                    CancelToken token) {
  if (candidates.empty()) {
    co_return Error(UV_EINVAL);
  }
  Loop* loop = Loop::Current();
  if (loop == nullptr) {
    co_return Error(UV_EBADF);
  }
  auto race = std::make_shared<Race>();
  race->cancel = std::make_shared<CancelSource>(CancelSource::Derived(token, loop));
  race->pending = candidates.size();
  race->started = candidates.size();
  const CancelToken race_token = race->cancel->Token();
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    (void)Spawn(loop, Attempt(race, candidates[i], i, options, race_token));
  }

  RaceAwaiter awaiter(race, token);
  auto raced = co_await awaiter;
  if (race->winner) {
    DialResult result;
    result.stream = race->winner;
    result.remote = race->winner_remote;
    result.attempts = race->started;
    co_return result;
  }
  co_return Error(raced.error());
}

std::vector<Endpoint> EndpointsFromAddresses(const std::vector<Address>& addresses,
                                             unsigned short default_port, int wanted_family) {
  std::vector<Endpoint> endpoints;
  endpoints.reserve(addresses.size());
  for (const Address& address : addresses) {
    if (wanted_family != AF_UNSPEC && address.family != wanted_family) {
      continue;
    }
    const unsigned short port = address.port != 0 ? address.port : default_port;
    Endpoint endpoint;
    const int rc = address.family == AF_INET6
                       ? Endpoint::ParseIpv6(address.ip.c_str(), port, &endpoint)
                       : Endpoint::ParseIpv4(address.ip.c_str(), port, &endpoint);
    if (rc == 0 && endpoint.valid()) {
      endpoints.push_back(endpoint);
    }
  }
  return endpoints;
}

// --- Dialer -------------------------------------------------------------------

Dialer::Dialer(std::shared_ptr<DnsCache> cache, int* error) : cache_(std::move(cache)) {
  if (error != nullptr) {
    *error = 0;
  }
}

std::shared_ptr<Dialer> Dialer::Create(std::shared_ptr<DnsCache> cache, int* error) {
  return std::shared_ptr<Dialer>(
      new Dialer(cache ? std::move(cache) : DnsCache::Default(), error));
}

std::shared_ptr<Resolver> Dialer::ResolverFor(Loop* loop, int* error) {
  for (auto& entry : resolvers_) {
    if (entry.first == loop) {
      return entry.second;
    }
  }
  std::shared_ptr<Resolver> resolver = loop->MakeResolver(error);
  if (resolver) {
    resolvers_.emplace_back(loop, resolver);
  }
  return resolver;
}

Task<Result<DialResult>> Dialer::DialEndpoint(Endpoint endpoint, CancelToken token) {
  if (!endpoint.valid()) {
    co_return Error(UV_EINVAL);
  }
  const auto connect_start = std::chrono::steady_clock::now();
  std::vector<Endpoint> single{endpoint};
  auto raced = co_await ConnectAny(std::move(single), options_, token);
  if (!raced) {
    co_return Error(raced.error());
  }
  raced->connect_time = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - connect_start);
  raced->dns_time = std::chrono::microseconds{0};
  co_return std::move(*raced);
}

Task<Result<DialResult>> Dialer::Dial(std::string host, unsigned short port, CancelToken token) {
  if (host.empty()) {
    co_return Error(UV_EINVAL);
  }
  if (!options_.ipv4 && !options_.ipv6) {
    co_return Error(UV_EINVAL);
  }

  // Numeric literal: the resolver has nothing to add, and asking it costs a
  // thread-pool round trip on two of the three platforms.
  Endpoint literal;
  const bool is_v4 = Endpoint::ParseIpv4(host.c_str(), port, &literal) == 0;
  const bool is_v6 = !is_v4 && Endpoint::ParseIpv6(host.c_str(), port, &literal) == 0;
  if (is_v4 || is_v6) {
    if ((is_v4 && !options_.ipv4) || (is_v6 && !options_.ipv6)) {
      co_return Error(UV_EAFNOSUPPORT);
    }
    auto direct = co_await DialEndpoint(literal, token);
    if (!direct) {
      co_return Error(direct.error());
    }
    co_return std::move(*direct);
  }

  Loop* loop = Loop::Current();
  if (loop == nullptr) {
    co_return Error(UV_EBADF);
  }
  int resolver_error = 0;
  auto resolver = ResolverFor(loop, &resolver_error);
  if (!resolver) {
    co_return Error(resolver_error != 0 ? resolver_error : UV_EINVAL);
  }

  ResolveOptions resolve_options;
  resolve_options.service = std::to_string(port);
  resolve_options.socktype = SOCK_STREAM;
  resolve_options.family = options_.ipv4 && options_.ipv6
                               ? AF_UNSPEC
                               : (options_.ipv6 ? AF_INET6 : AF_INET);

  const auto dns_start = std::chrono::steady_clock::now();
  auto cache = options_.bypass_cache ? nullptr : cache_;
  auto looked = co_await ResolveWithCache(resolver.get(), cache, host, resolve_options, token);
  if (!looked) {
    co_return Error(looked.error());
  }
  const auto dns_time = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - dns_start);
  if (looked->negative) {
    co_return Error(UV_EAI_NONAME);
  }
  auto endpoints =
      EndpointsFromAddresses(looked->addresses, port, resolve_options.family);
  if (endpoints.empty()) {
    co_return Error(UV_EAI_NODATA);
  }
  auto ordered = OrderForHappyEyeballs(std::move(endpoints), options_);
  const auto connect_start = std::chrono::steady_clock::now();
  auto raced = co_await ConnectAny(std::move(ordered), options_, token);
  if (!raced) {
    co_return Error(raced.error());
  }
  raced->connect_time = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - connect_start);
  raced->dns_time = dns_time;
  raced->from_cache = looked->from_cache;
  co_return std::move(*raced);
}

#endif  // UVPP_HAS_DNS

}  // namespace uvpp
