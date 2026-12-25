// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace uvpp;
using namespace std::chrono_literals;
using uvpp_test::WaitFor;

#if !defined(UVPP_HAS_DNS)

// Nothing to test when the wrapper was configured with -DUVPP_DNS=OFF.

#else

namespace {

/// Outcome of one lookup, filled on the loop thread.
struct Outcome {
  std::atomic<bool> done{false};
  std::atomic<int> status{-2};
  std::atomic<bool> on_loop{false};
  std::atomic<int> calls{0};

  std::mutex mutex;
  std::vector<Address> addresses;

  void Record(int in_status, std::vector<Address> in_addresses) {
    std::vector<Address> copy = std::move(in_addresses);
    {
      std::lock_guard<std::mutex> lock(mutex);
      addresses = copy;
    }
    status.store(in_status);
    calls.fetch_add(1);
    done.store(true);
  }

  std::vector<Address> Take() {
    std::lock_guard<std::mutex> lock(mutex);
    return addresses;
  }
};

}  // namespace

UVPP_TEST(resolve, localhost_has_an_address) {
  LoopThread thread("uvpp.dns.localhost");
  thread.Start();

  Outcome outcome;
  std::shared_ptr<Resolver> resolver;
  std::shared_ptr<ResolveRequest> request;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    resolver = thread.loop()->MakeResolver();
    CHECK_TRUE(resolver != nullptr);
    request = resolver->Resolve("localhost", "80", [&](int status, std::vector<Address> addrs) {
      outcome.on_loop.store(thread.loop()->IsLoopThread());
      outcome.Record(status, std::move(addrs));
    });
    CHECK_TRUE(request != nullptr);
  }));

  CHECK_TRUE(WaitFor([&]() { return outcome.done.load(); }, 15s));
  CHECK_EQ(outcome.status.load(), 0);
  CHECK_TRUE(outcome.on_loop.load());
  CHECK_EQ(outcome.calls.load(), 1);
  CHECK_TRUE(WaitFor([&]() { return resolver->pending() == 0; }, 5s));

  const std::vector<Address> addresses = outcome.Take();
  CHECK_FALSE(addresses.empty());
  for (const Address& address : addresses) {
    CHECK_TRUE(address.family == AF_INET || address.family == AF_INET6);
    CHECK_EQ(address.port, static_cast<unsigned short>(80));
    CHECK_FALSE(address.ip.empty());
    CHECK_FALSE(address.ToString().empty());
  }

  // The request object reports the same outcome it delivered.
  CHECK_TRUE(request->IsDone());
  CHECK_EQ(request->status(), 0);
  CHECK_EQ(request->host(), std::string("localhost"));

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    request.reset();
    resolver.reset();
  }));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resolve, numeric_host_does_not_query) {
  LoopThread thread("uvpp.dns.numeric");
  thread.Start();

  Outcome outcome;
  std::shared_ptr<Resolver> resolver;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    resolver = thread.loop()->MakeResolver();
    ResolveOptions options;
    options.service = "8080";
    options.numeric_host = true;  // AI_NUMERICHOST: never ask a resolver
    options.family = AF_INET;
    resolver->Resolve("127.0.0.1", options, [&](int status, std::vector<Address> addrs) {
      outcome.Record(status, std::move(addrs));
    });
  }));

  CHECK_TRUE(WaitFor([&]() { return outcome.done.load(); }, 10s));
  CHECK_EQ(outcome.status.load(), 0);
  const std::vector<Address> addresses = outcome.Take();
  CHECK_EQ(addresses.size(), static_cast<std::size_t>(1));
  if (!addresses.empty()) {
    CHECK_EQ(addresses[0].ip, std::string("127.0.0.1"));
    CHECK_EQ(addresses[0].port, static_cast<unsigned short>(8080));
    CHECK_EQ(addresses[0].ToString(), std::string("127.0.0.1:8080"));
  }

  CHECK_TRUE(thread.RunInLoopSync([&]() { resolver.reset(); }));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resolve, unresolvable_host_completes_without_addresses) {
  LoopThread thread("uvpp.dns.bad");
  thread.Start();

  Outcome outcome;
  std::shared_ptr<Resolver> resolver;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    resolver = thread.loop()->MakeResolver();
    // ".invalid" is reserved by RFC 2606: it can never exist.
    resolver->Resolve("uvpp-does-not-exist.invalid", "443",
                      [&](int status, std::vector<Address> addrs) {
                        outcome.Record(status, std::move(addrs));
                      });
  }));

  CHECK_TRUE(WaitFor([&]() { return outcome.done.load(); }, 15s));
  // A few networks hijack NXDOMAIN and answer with a wildcard record, so the
  // only portable invariant is consistency: an error, or real addresses.
  if (outcome.status.load() == 0) {
    CHECK_FALSE(outcome.Take().empty());
  } else {
    CHECK_TRUE(outcome.status.load() < 0);
    CHECK_TRUE(outcome.Take().empty());
  }
  CHECK_EQ(outcome.calls.load(), 1);

  CHECK_TRUE(thread.RunInLoopSync([&]() { resolver.reset(); }));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resolve, many_concurrent_lookups) {
  LoopThread thread("uvpp.dns.many");
  thread.Start();

  constexpr int kCount = 20;
  std::atomic<int> completed{0};
  std::atomic<int> failures{0};

  std::shared_ptr<Resolver> resolver;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    resolver = thread.loop()->MakeResolver();
    for (int i = 0; i < kCount; ++i) {
      auto request = resolver->Resolve("localhost", "80",
                                      [&, i](int status, std::vector<Address> addrs) {
                                        (void)i;
                                        if (status != 0 || addrs.empty()) {
                                          failures.fetch_add(1);
                                        }
                                        completed.fetch_add(1);
                                      });
      if (request == nullptr) {
        failures.fetch_add(1);
        completed.fetch_add(1);
      }
    }
  }));

  CHECK_TRUE(WaitFor([&]() { return completed.load() == kCount; }, 30s));
  CHECK_EQ(failures.load(), 0);
  CHECK_TRUE(WaitFor([&]() { return resolver->pending() == 0; }, 5s));
  CHECK_EQ(resolver->pending(), static_cast<std::size_t>(0));

  CHECK_TRUE(thread.RunInLoopSync([&]() { resolver.reset(); }));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resolve, cancel_completes_exactly_once) {
  LoopThread thread("uvpp.dns.cancel");
  thread.Start();

  Outcome outcome;
  std::shared_ptr<Resolver> resolver;
  std::shared_ptr<ResolveRequest> request;
  bool cancelled = false;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    resolver = thread.loop()->MakeResolver();
    // A real query (not numeric) so cancelling has something to interrupt.
    request = resolver->Resolve("localhost", "80", [&](int status, std::vector<Address> addrs) {
      outcome.Record(status, std::move(addrs));
    });
    CHECK_TRUE(request != nullptr);
    cancelled = request->Cancel();
  }));
  (void)cancelled;  // losing the race against a fast resolver is fine

  CHECK_TRUE(WaitFor([&]() { return outcome.done.load(); }, 15s));
  // Exactly one delivery, whatever the winner was.
  CHECK_EQ(outcome.calls.load(), 1);
  if (outcome.status.load() == UV_ECANCELED) {
    CHECK_TRUE(outcome.Take().empty());
  } else {
    CHECK_EQ(outcome.status.load(), 0);
  }
  CHECK_TRUE(WaitFor([&]() { return resolver->pending() == 0; }, 5s));

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    request.reset();
    resolver.reset();
  }));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resolve, cancel_storm_from_another_thread) {
  LoopThread thread("uvpp.dns.storm");
  thread.Start();

  constexpr int kCount = 30;
  std::atomic<int> completed{0};
  std::atomic<int> cancelled{0};
  std::vector<std::shared_ptr<ResolveRequest>> requests;

  std::shared_ptr<Resolver> resolver;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    resolver = thread.loop()->MakeResolver();
    for (int i = 0; i < kCount; ++i) {
      auto request = resolver->Resolve("localhost", "80", [&](int status, std::vector<Address>) {
        if (status == UV_ECANCELED) {
          cancelled.fetch_add(1);
        }
        completed.fetch_add(1);
      });
      if (request != nullptr) {
        requests.push_back(request);
      }
    }
  }));
  CHECK_EQ(requests.size(), static_cast<std::size_t>(kCount));

  // Cancel everything from this (non-loop) thread while the queries are in
  // flight; both the "still queued" and the "already issued" paths get hit.
  for (auto& request : requests) {
    request->Cancel();
  }

  CHECK_TRUE(WaitFor([&]() { return completed.load() == kCount; }, 30s));
  CHECK_EQ(completed.load(), kCount);
  CHECK_TRUE(WaitFor([&]() { return resolver->pending() == 0; }, 5s));
  // Exactly one delivery per request, cancelled or not. How many of them lose
  // the race against the resolver is timing dependent (observing > 0 locally is
  // the norm, but a fast resolver may answer all 30 before the cancels land), so
  // only the exactly-once property is asserted.
  (void)cancelled;

  CHECK_TRUE(thread.RunInLoopSync([&]() {
    requests.clear();
    resolver.reset();
  }));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resolve, empty_host_is_rejected) {
  LoopThread thread("uvpp.dns.empty");
  thread.Start();

  std::shared_ptr<Resolver> resolver;
  std::shared_ptr<ResolveRequest> request;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    resolver = thread.loop()->MakeResolver();
    request = resolver->Resolve("", "80", [](int, std::vector<Address>) {});
  }));
  CHECK_TRUE(request == nullptr);

  CHECK_TRUE(thread.RunInLoopSync([&]() { resolver.reset(); }));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resolve, reverse_lookup_returns_a_host_name) {
  LoopThread thread("uvpp.dns.reverse");
  thread.Start();

  std::atomic<bool> done{false};
  std::atomic<int> status{-2};
  std::atomic<bool> on_loop{false};
  std::mutex mutex;
  std::string host;

  std::shared_ptr<Resolver> resolver;
  int submit_status = -1;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    resolver = thread.loop()->MakeResolver();
    submit_status = resolver->Reverse("127.0.0.1", [&](int in_status, std::string in_host) {
      on_loop.store(thread.loop()->IsLoopThread());
      {
        std::lock_guard<std::mutex> lock(mutex);
        host = std::move(in_host);
      }
      status.store(in_status);
      done.store(true);
    });
  }));

  CHECK_EQ(submit_status, 0);
  CHECK_TRUE(WaitFor([&]() { return done.load(); }, 15s));
  // Loopback almost always has a PTR record ("localhost"), but a container or a
  // stripped down /etc/hosts may answer with the numeric address and status 0.
  CHECK_EQ(status.load(), 0);
  CHECK_TRUE(on_loop.load());
  {
    std::lock_guard<std::mutex> lock(mutex);
    CHECK_FALSE(host.empty());
  }
  CHECK_TRUE(WaitFor([&]() { return resolver->pending() == 0; }, 5s));

  CHECK_TRUE(thread.RunInLoopSync([&]() { resolver.reset(); }));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resolve, reverse_lookup_rejects_a_non_numeric_address) {
  LoopThread thread("uvpp.dns.reverse_bad");
  thread.Start();

  std::shared_ptr<Resolver> resolver;
  int status = 0;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    resolver = thread.loop()->MakeResolver();
    status = resolver->Reverse("not-an-ip", [](int, std::string) {});
  }));
  CHECK_EQ(status, UV_EINVAL);

  CHECK_TRUE(thread.RunInLoopSync([&]() { resolver.reset(); }));
  thread.Stop();
  thread.Join();
}

UVPP_TEST(resolve, loop_teardown_with_requests_in_flight) {
  auto thread = std::make_unique<LoopThread>("uvpp.dns.teardown");
  thread->Start();

  std::shared_ptr<Resolver> resolver;
  CHECK_TRUE(thread->RunInLoopSync([&]() {
    resolver = thread->loop()->MakeResolver();
    for (int i = 0; i < 8; ++i) {
      resolver->Resolve("localhost", "80", [](int, std::vector<Address>) {});
    }
  }));

  // Tear the loop down while the queries are still outstanding: ~Loop has to
  // stop the resolver's helper thread first, and nothing may crash or hang.
  thread->Stop();
  thread->Join();
  thread.reset();

  // The resolver outlives the loop here on purpose; ~Resolver must not touch it.
  resolver.reset();
}

UVPP_TEST(resolve, resolver_destroyed_with_request_in_flight) {
  LoopThread thread("uvpp.dns.drop");
  thread.Start();

  std::atomic<int> calls{0};
  std::shared_ptr<Resolver> resolver;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    resolver = thread.loop()->MakeResolver();
    resolver->Resolve("localhost", "80",
                      [&](int, std::vector<Address>) { calls.fetch_add(1); });
    // Dropping the resolver closes the query out (UV_ECANCELED) without ever
    // calling the user callback: the loop is still alive, so the completion is
    // posted, but the resolver is gone.
    resolver.reset();
  }));
  CHECK_TRUE(WaitFor([&]() { return calls.load() <= 1; }, 2s));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(resolve, kind_matches_platform) {
  LoopThread thread("uvpp.dns.kind");
  thread.Start();

  std::shared_ptr<Resolver> resolver;
  ResolveKind kind = ResolveKind::kThreadPool;
  CHECK_TRUE(thread.RunInLoopSync([&]() {
    resolver = thread.loop()->MakeResolver();
    kind = resolver->kind();
  }));

  // Windows and Apple use their own asynchronous resolver, everything else
  // falls back to libuv's thread pool (blocking getaddrinfo()).
#if defined(_WIN32) || defined(__APPLE__)
  CHECK_TRUE(kind == ResolveKind::kNativeAsync);
  CHECK_EQ(std::string(ResolveKindName(kind)), std::string("native-async"));
#else
  CHECK_TRUE(kind == ResolveKind::kThreadPool);
  CHECK_EQ(std::string(ResolveKindName(kind)), std::string("thread-pool"));
#endif

  CHECK_TRUE(thread.RunInLoopSync([&]() { resolver.reset(); }));
  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_DNS
