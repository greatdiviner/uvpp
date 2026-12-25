// v4.06: signaling transport race (QUIC / TLS-TCP), sticky cache, backoff and
// keepalive accounting.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::CancelSource;
using uvpp::CancelToken;
using uvpp::Endpoint;
using uvpp::Error;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
using namespace uvpp::signaling;

constexpr int kPending = 12345;

struct Outcome {
  uvpp_test::Cell<int> done{kPending};
  int error = 0;
  SignalingConnection connection;
};

Endpoint EndpointFor(unsigned short port) {
  Endpoint endpoint;
  Endpoint::ParseIpv4("203.0.113.9", port, &endpoint);
  return endpoint;
}

SignalingEndpoint BaseEndpoint(const std::string& id = "signal-1") {
  SignalingEndpoint endpoint;
  endpoint.server_id = id;
  endpoint.quic_endpoint = EndpointFor(4433);
  endpoint.tls_endpoint = EndpointFor(443);
  endpoint.server_name = "signal.example";
  endpoint.alpn = "uvpp-signal";
  endpoint.verify_peer = true;
  return endpoint;
}

SignalingRacePolicy FastPolicy() {
  SignalingRacePolicy policy;
  policy.connect_timeout = 500ms;
  policy.happy_eyeballs_delay = 0ms;
  policy.backoff_initial = 10ms;
  policy.backoff_max = 20ms;
  policy.backoff_jitter = 0.0;
  policy.cache_ttl = 600000ms;
  policy.max_race_rounds = 1;
  policy.keepalive_interval = 1000ms;
  policy.keepalive_max_missed = 3;
  return policy;
}

Result<std::shared_ptr<Stream>> FakeStream() {
  return std::shared_ptr<Stream>(MockStream::Create());
}

Task<void> RunDialTask(std::shared_ptr<SignalingTransportDialer> dialer, CancelToken token,
                       Outcome* outcome) {
  auto result = co_await dialer->Dial(token);
  if (result) {
    outcome->connection = std::move(*result);
    outcome->error = 0;
  } else {
    outcome->error = result.error();
  }
  outcome->done = 1;
}

void StartDial(const std::shared_ptr<SignalingTransportDialer>& dialer, CancelToken token,
               Outcome* outcome) {
  UVPP_GO(uvpp::Loop::Current(), RunDialTask(dialer, token, outcome));
}

Task<void> WaitKeepaliveTask(std::shared_ptr<SignalingKeepalive> keepalive, CancelToken token,
                             uvpp_test::Cell<int>* result) {
  auto waited = co_await keepalive->Wait(token);
  *result = waited ? 0 : waited.error();
}

Task<void> InvokeDialFnTask(SignalingDialFn fn, SignalingEndpoint endpoint,
                            SignalingTransportKind kind, uvpp_test::Cell<int>* result) {
  auto dialed = co_await fn(endpoint, kind, CancelToken{});
  *result = dialed ? 0 : dialed.error();
}

class LoopFixture {
 public:
  LoopFixture() : thread_("uvpp.p2p.signal") {}
  int Start() { return thread_.Start(); }
  uvpp::Loop* loop() const noexcept { return thread_.loop(); }
  void RunInLoopSync(const std::function<void()>& fn) { thread_.RunInLoopSync(fn); }

 private:
  LoopThread thread_;
};

}  // namespace

UVPP_TEST(signaling_transport, cache_ttl_key_isolation_and_validation) {
  SignalingTransportCache cache;
  SignalingEndpoint endpoint = BaseEndpoint();
  cache.Store(endpoint, SignalingTransportKind::kQuic, 1000, 500ms);
  CHECK_EQ(cache.size(), std::size_t{1});
  auto hit = cache.Lookup(endpoint, 1499);
  CHECK(hit.has_value());
  CHECK(*hit == SignalingTransportKind::kQuic);
  CHECK_FALSE(cache.Lookup(endpoint, 1500).has_value());

  SignalingEndpoint other_id = endpoint;
  other_id.server_id = "signal-2";
  CHECK_FALSE(cache.Lookup(other_id, 1200).has_value());
  SignalingEndpoint other_endpoint = endpoint;
  other_endpoint.quic_endpoint = EndpointFor(9443);
  CHECK_FALSE(cache.Lookup(other_endpoint, 1200).has_value());
  SignalingEndpoint other_name = endpoint;
  other_name.server_name = "other.example";
  CHECK_FALSE(cache.Lookup(other_name, 1200).has_value());
  SignalingEndpoint other_alpn = endpoint;
  other_alpn.alpn = "other-alpn";
  CHECK_FALSE(cache.Lookup(other_alpn, 1200).has_value());
  SignalingEndpoint other_tls = endpoint;
  other_tls.tls_endpoint = EndpointFor(8443);
  CHECK_FALSE(cache.Lookup(other_tls, 1200).has_value());

  // Storing the same key replaces the entry; zero TTL erases it.
  cache.Store(endpoint, SignalingTransportKind::kTlsTcp, 1100, 500ms);
  auto replaced = cache.Lookup(endpoint, 1200);
  CHECK(replaced.has_value());
  CHECK(*replaced == SignalingTransportKind::kTlsTcp);
  cache.Store(endpoint, SignalingTransportKind::kQuic, 1200, 0ms);
  CHECK_FALSE(cache.Lookup(endpoint, 1200).has_value());
  cache.Store(endpoint, SignalingTransportKind::kQuic, 1200, 500ms);
  cache.Erase(endpoint);
  CHECK_EQ(cache.size(), std::size_t{0});
  cache.Store(endpoint, SignalingTransportKind::kQuic, 1200, 500ms);
  cache.Clear();
  CHECK_EQ(cache.size(), std::size_t{0});

  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  fixture.RunInLoopSync([&]() {
    auto policy = FastPolicy();
    SignalingTransportDialers dialers;
    SignalingEndpoint bad;
    CHECK_FALSE(SignalingTransportDialer::Create(fixture.loop(), bad, policy, dialers));
    {
      SignalingRacePolicy broken = policy;
      broken.connect_timeout = 0ms;
      SignalingTransportDialers valid;
      valid.quic = [](const SignalingEndpoint&, SignalingTransportKind, CancelToken)
          -> Task<Result<std::shared_ptr<Stream>>> { co_return FakeStream(); };
      CHECK_FALSE(SignalingTransportDialer::Create(fixture.loop(), endpoint, broken, valid));
      broken = policy;
      broken.backoff_jitter = 1.5;
      CHECK_FALSE(SignalingTransportDialer::Create(fixture.loop(), endpoint, broken, valid));
      broken = policy;
      broken.keepalive_max_missed = 0;
      CHECK_FALSE(SignalingTransportDialer::Create(fixture.loop(), endpoint, broken, valid));
    }
  });
}

UVPP_TEST(signaling_transport, quic_wins_race_cancels_loser_and_cache_makes_sticky) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto loser_cancelled = std::make_shared<std::atomic<int>>(0);
  auto quic_calls = std::make_shared<std::atomic<int>>(0);
  auto tls_calls = std::make_shared<std::atomic<int>>(0);
  SignalingTransportDialers dialers;
  dialers.quic = [quic_calls](const SignalingEndpoint&, SignalingTransportKind, CancelToken)
      -> Task<Result<std::shared_ptr<Stream>>> {
    (*quic_calls)++;
    co_return FakeStream();
  };
  dialers.tls_tcp = [loser_cancelled, tls_calls](const SignalingEndpoint&, SignalingTransportKind,
                                                CancelToken token)
      -> Task<Result<std::shared_ptr<Stream>>> {
    (*tls_calls)++;
    auto slept = co_await uvpp::SleepFor(200ms, token);
    if (!slept) {
      (*loser_cancelled)++;
      co_return Error(slept.error());
    }
    co_return FakeStream();
  };
  auto cache = std::make_shared<SignalingTransportCache>();
  auto policy = FastPolicy();
  policy.happy_eyeballs_delay = 150ms;
  std::shared_ptr<SignalingTransportDialer> dialer;
  fixture.RunInLoopSync([&]() {
    auto created = SignalingTransportDialer::Create(fixture.loop(), BaseEndpoint(), policy, dialers,
                                                    cache);
    CHECK(static_cast<bool>(created));
    if (created) dialer = *created;
  });
  CHECK_TRUE(dialer != nullptr);

  Outcome first;
  fixture.RunInLoopSync([&]() { StartDial(dialer, CancelToken{}, &first); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return first.done.get() == 1; }, 5s));
  CHECK_EQ(first.error, 0);
  CHECK(first.connection.kind == SignalingTransportKind::kQuic);
  CHECK(first.connection.keepalive != nullptr);
  CHECK_EQ(first.connection.attempts, std::size_t{2});
  CHECK_FALSE(first.connection.from_cache);
  CHECK_EQ(quic_calls->load(), 1);
  CHECK_EQ(tls_calls->load(), 1);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return loser_cancelled->load() == 1; }, 2s));
  CHECK_EQ(cache->size(), std::size_t{1});
  auto cached = cache->Lookup(BaseEndpoint(),
                              static_cast<std::int64_t>(uvpp::MonotonicNanos() / 1'000'000ull));
  CHECK(cached.has_value());
  CHECK(*cached == SignalingTransportKind::kQuic);

  // The second dial starts the cached QUIC candidate first; TLS waits the
  // Happy Eyeballs delay and loses to the immediate cached winner.
  Outcome second;
  fixture.RunInLoopSync([&]() { StartDial(dialer, CancelToken{}, &second); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second.done.get() == 1; }, 5s));
  CHECK_EQ(second.error, 0);
  CHECK(second.connection.kind == SignalingTransportKind::kQuic);
  CHECK_TRUE(second.connection.from_cache);
  CHECK_EQ(second.connection.attempts, std::size_t{2});
  CHECK_EQ(quic_calls->load(), 2);
  // TLS was still in its Happy Eyeballs delay, so it never invoked the dialer.
  CHECK_EQ(tls_calls->load(), 1);
  CHECK_EQ(loser_cancelled->load(), 1);

  fixture.RunInLoopSync([&]() {
    CHECK_EQ(dialer->stats().dials, std::uint64_t{2});
    CHECK_EQ(dialer->stats().races, std::uint64_t{2});
    CHECK_EQ(dialer->stats().quic_wins, std::uint64_t{2});
    CHECK_EQ(dialer->stats().cache_hits, std::uint64_t{1});
    CHECK_GE(dialer->stats().losing_attempts_cancelled, std::uint64_t{2});
    CHECK_TRUE(dialer->stats().tls_tcp_wins == 0);
  });
}

UVPP_TEST(signaling_transport, tls_tcp_wins_and_becomes_cached_sticky_preference) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto quic_calls = std::make_shared<std::atomic<int>>(0);
  SignalingTransportDialers dialers;
  dialers.quic = [quic_calls](const SignalingEndpoint&, SignalingTransportKind, CancelToken)
      -> Task<Result<std::shared_ptr<Stream>>> {
    (*quic_calls)++;
    co_return Error(UV_ECONNREFUSED);
  };
  dialers.tls_tcp = [](const SignalingEndpoint&, SignalingTransportKind, CancelToken)
      -> Task<Result<std::shared_ptr<Stream>>> { co_return FakeStream(); };
  auto cache = std::make_shared<SignalingTransportCache>();
  auto policy = FastPolicy();
  policy.happy_eyeballs_delay = 250ms;
  std::shared_ptr<SignalingTransportDialer> dialer;
  fixture.RunInLoopSync([&]() {
    auto created = SignalingTransportDialer::Create(fixture.loop(), BaseEndpoint("s-tls"), policy,
                                                    dialers, cache);
    CHECK(static_cast<bool>(created));
    if (created) dialer = *created;
  });
  Outcome first;
  fixture.RunInLoopSync([&]() { StartDial(dialer, CancelToken{}, &first); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return first.done.get() == 1; }, 5s));
  CHECK_EQ(first.error, 0);
  CHECK(first.connection.kind == SignalingTransportKind::kTlsTcp);
  CHECK_EQ(quic_calls->load(), 1);

  // Make QUIC healthy on the second dial: the cached TLS candidate is sticky
  // and wins before QUIC's delayed start.
  auto quic_healthy = std::make_shared<std::atomic<int>>(0);
  dialers.quic = [quic_healthy](const SignalingEndpoint&, SignalingTransportKind, CancelToken)
      -> Task<Result<std::shared_ptr<Stream>>> {
    (*quic_healthy)++;
    co_return FakeStream();
  };
  std::shared_ptr<SignalingTransportDialer> dialer2;
  fixture.RunInLoopSync([&]() {
    auto created = SignalingTransportDialer::Create(fixture.loop(), BaseEndpoint("s-tls"), policy,
                                                    dialers, cache);
    CHECK(static_cast<bool>(created));
    if (created) dialer2 = *created;
  });
  Outcome second;
  fixture.RunInLoopSync([&]() { StartDial(dialer2, CancelToken{}, &second); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second.done.get() == 1; }, 5s));
  CHECK_EQ(second.error, 0);
  CHECK(second.connection.kind == SignalingTransportKind::kTlsTcp);
  CHECK_TRUE(second.connection.from_cache);
  // QUIC's delayed start is cancelled before its dialer runs (or is cancelled
  // by the winner immediately after).
  CHECK_TRUE(quic_healthy->load() <= 1);
}

UVPP_TEST(signaling_transport, security_failure_stops_race_without_fallback_or_cache) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto quic_cancelled = std::make_shared<std::atomic<int>>(0);
  SignalingTransportDialers dialers;
  dialers.quic = [quic_cancelled](const SignalingEndpoint&, SignalingTransportKind,
                                  CancelToken token) -> Task<Result<std::shared_ptr<Stream>>> {
    auto slept = co_await uvpp::SleepFor(300ms, token);
    if (!slept) {
      (*quic_cancelled)++;
      co_return Error(slept.error());
    }
    co_return FakeStream();
  };
  dialers.tls_tcp = [](const SignalingEndpoint&, SignalingTransportKind, CancelToken)
      -> Task<Result<std::shared_ptr<Stream>>> { co_return Error(UV_EACCES); };
  auto cache = std::make_shared<SignalingTransportCache>();
  auto policy = FastPolicy();
  policy.max_race_rounds = 5;
  std::shared_ptr<SignalingTransportDialer> dialer;
  fixture.RunInLoopSync([&]() {
    auto created = SignalingTransportDialer::Create(fixture.loop(), BaseEndpoint("s-sec"), policy,
                                                    dialers, cache);
    CHECK(static_cast<bool>(created));
    if (created) dialer = *created;
  });
  Outcome outcome;
  fixture.RunInLoopSync([&]() { StartDial(dialer, CancelToken{}, &outcome); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.get() == 1; }, 5s));
  CHECK_EQ(outcome.error, UV_EACCES);
  CHECK_EQ(cache->size(), std::size_t{0});
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return quic_cancelled->load() == 1; }, 2s));
  fixture.RunInLoopSync([&]() {
    CHECK_EQ(dialer->stats().secure_failures, std::uint64_t{1});
    CHECK_EQ(dialer->stats().retries, std::uint64_t{0});
    CHECK_EQ(dialer->stats().round_failures, std::uint64_t{0});
    CHECK_TRUE(dialer->stats().quic_wins == 0);
    CHECK_TRUE(dialer->stats().tls_tcp_wins == 0);
  });
}

UVPP_TEST(signaling_transport, backoff_retries_until_tls_succeeds) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto tls_attempts = std::make_shared<std::atomic<int>>(0);
  SignalingTransportDialers dialers;
  dialers.quic = [](const SignalingEndpoint&, SignalingTransportKind, CancelToken)
      -> Task<Result<std::shared_ptr<Stream>>> { co_return Error(UV_ECONNREFUSED); };
  dialers.tls_tcp = [tls_attempts](const SignalingEndpoint&, SignalingTransportKind, CancelToken)
      -> Task<Result<std::shared_ptr<Stream>>> {
    const int attempt = ++(*tls_attempts);
    if (attempt < 3) co_return Error(UV_ECONNREFUSED);
    co_return FakeStream();
  };
  auto cache = std::make_shared<SignalingTransportCache>();
  auto policy = FastPolicy();
  policy.max_race_rounds = 5;
  policy.backoff_initial = 5ms;
  policy.backoff_max = 10ms;
  std::shared_ptr<SignalingTransportDialer> dialer;
  fixture.RunInLoopSync([&]() {
    auto created = SignalingTransportDialer::Create(fixture.loop(), BaseEndpoint("s-backoff"),
                                                    policy, dialers, cache);
    CHECK(static_cast<bool>(created));
    if (created) dialer = *created;
  });
  Outcome outcome;
  fixture.RunInLoopSync([&]() { StartDial(dialer, CancelToken{}, &outcome); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.get() == 1; }, 5s));
  CHECK_EQ(outcome.error, 0);
  CHECK(outcome.connection.kind == SignalingTransportKind::kTlsTcp);
  CHECK_EQ(outcome.connection.rounds, std::uint32_t{2});
  CHECK_EQ(tls_attempts->load(), 3);
  fixture.RunInLoopSync([&]() {
    CHECK_EQ(dialer->stats().dials, std::uint64_t{1});
    CHECK_EQ(dialer->stats().races, std::uint64_t{3});
    CHECK_EQ(dialer->stats().round_failures, std::uint64_t{2});
    CHECK_EQ(dialer->stats().retries, std::uint64_t{2});
    CHECK_EQ(dialer->stats().tls_tcp_wins, std::uint64_t{1});
    CHECK_FALSE(dialer->policy().allow_plaintext);
  });
  CHECK_EQ(cache->size(), std::size_t{1});
}

UVPP_TEST(signaling_transport, all_candidates_fail_respects_max_rounds_and_caller_cancel) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  SignalingTransportDialers failing;
  failing.quic = [](const SignalingEndpoint&, SignalingTransportKind, CancelToken)
      -> Task<Result<std::shared_ptr<Stream>>> { co_return Error(UV_ECONNREFUSED); };
  failing.tls_tcp = [](const SignalingEndpoint&, SignalingTransportKind, CancelToken)
      -> Task<Result<std::shared_ptr<Stream>>> { co_return Error(UV_ETIMEDOUT); };
  auto policy = FastPolicy();
  policy.max_race_rounds = 1;
  std::shared_ptr<SignalingTransportDialer> dialer;
  fixture.RunInLoopSync([&]() {
    auto created = SignalingTransportDialer::Create(fixture.loop(), BaseEndpoint("s-fail"), policy,
                                                    failing, nullptr);
    CHECK(static_cast<bool>(created));
    if (created) dialer = *created;
  });
  Outcome failed;
  fixture.RunInLoopSync([&]() { StartDial(dialer, CancelToken{}, &failed); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return failed.done.get() == 1; }, 5s));
  CHECK(failed.error == UV_ECONNREFUSED || failed.error == UV_ETIMEDOUT);
  fixture.RunInLoopSync([&]() {
    CHECK_EQ(dialer->stats().round_failures, std::uint64_t{1});
    CHECK_EQ(dialer->stats().retries, std::uint64_t{0});
    CHECK_EQ(dialer->stats().dials, std::uint64_t{1});
  });

  // A second round is allowed when max_race_rounds > 1 and eventually yields
  // the last observed error once the budget is exhausted.
  auto policy_two = FastPolicy();
  policy_two.max_race_rounds = 2;
  policy_two.backoff_initial = 1ms;
  policy_two.backoff_max = 1ms;
  std::shared_ptr<SignalingTransportDialer> two_rounds;
  fixture.RunInLoopSync([&]() {
    auto created = SignalingTransportDialer::Create(fixture.loop(), BaseEndpoint("s-fail2"),
                                                    policy_two, failing, nullptr);
    CHECK(static_cast<bool>(created));
    if (created) two_rounds = *created;
  });
  Outcome failed2;
  fixture.RunInLoopSync([&]() { StartDial(two_rounds, CancelToken{}, &failed2); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return failed2.done.get() == 1; }, 5s));
  CHECK(failed2.error == UV_ECONNREFUSED || failed2.error == UV_ETIMEDOUT);
  fixture.RunInLoopSync([&]() {
    CHECK_EQ(two_rounds->stats().round_failures, std::uint64_t{2});
    CHECK_EQ(two_rounds->stats().retries, std::uint64_t{1});
  });
}

UVPP_TEST(signaling_transport, caller_cancel_and_close) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto started = std::make_shared<std::atomic<int>>(0);
  SignalingTransportDialers hanging;
  hanging.quic = [started](const SignalingEndpoint&, SignalingTransportKind, CancelToken token)
      -> Task<Result<std::shared_ptr<Stream>>> {
    (*started)++;
    auto slept = co_await uvpp::SleepFor(5s, token);
    if (!slept) co_return Error(slept.error());
    co_return FakeStream();
  };
  hanging.tls_tcp = [started](const SignalingEndpoint&, SignalingTransportKind, CancelToken token)
      -> Task<Result<std::shared_ptr<Stream>>> {
    (*started)++;
    auto slept = co_await uvpp::SleepFor(5s, token);
    if (!slept) co_return Error(slept.error());
    co_return FakeStream();
  };
  auto policy = FastPolicy();
  policy.max_race_rounds = 0;
  std::shared_ptr<SignalingTransportDialer> dialer;
  auto source = std::make_shared<CancelSource>(fixture.loop());
  fixture.RunInLoopSync([&]() {
    auto created = SignalingTransportDialer::Create(fixture.loop(), BaseEndpoint("s-cancel"), policy,
                                                    hanging, nullptr);
    CHECK(static_cast<bool>(created));
    if (created) dialer = *created;
  });
  Outcome outcome;
  fixture.RunInLoopSync([&]() { StartDial(dialer, source->Token(), &outcome); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return started->load() == 2; }, 2s));
  fixture.RunInLoopSync([&]() { source->Cancel(UV_ECANCELED); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.get() == 1; }, 3s));
  CHECK_EQ(outcome.error, UV_ECANCELED);
  fixture.RunInLoopSync([&]() {
    CHECK_EQ(dialer->stats().dials, std::uint64_t{1});
    dialer->Close();
  });
  Outcome closed_outcome;
  fixture.RunInLoopSync([&]() { StartDial(dialer, CancelToken{}, &closed_outcome); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return closed_outcome.done.get() == 1; }, 2s));
  CHECK_EQ(closed_outcome.error, UV_EINVAL);
}

UVPP_TEST(signaling_transport, keepalive_accounting_expiry_and_wait) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  std::shared_ptr<SignalingKeepalive> keepalive;
  std::shared_ptr<MockStream> stream;
  fixture.RunInLoopSync([&]() {
    stream = MockStream::Create(fixture.loop());
    SignalingKeepalive::Options options;
    options.interval = 100ms;
    options.max_missed = 3;
    auto created = SignalingKeepalive::Create(fixture.loop(), stream,
                                              SignalingTransportKind::kTlsTcp, options);
    CHECK(static_cast<bool>(created));
    if (created) keepalive = *created;
  });
  CHECK_TRUE(keepalive != nullptr);
  keepalive->OnPong(1000);
  CHECK_EQ(keepalive->missed(1000), std::uint32_t{0});
  CHECK_FALSE(keepalive->expired(1000));
  CHECK_EQ(keepalive->missed(1199), std::uint32_t{1});
  CHECK_EQ(keepalive->missed(1299), std::uint32_t{2});
  CHECK_FALSE(keepalive->expired(1299));
  CHECK_TRUE(keepalive->expired(1300));
  CHECK_EQ(keepalive->missed(1300), std::uint32_t{3});
  keepalive->Touch(1300);
  CHECK_EQ(keepalive->missed(1300), std::uint32_t{0});
  CHECK_FALSE(keepalive->expired(1300));
  CHECK_EQ(static_cast<int>(keepalive->kind()), static_cast<int>(SignalingTransportKind::kTlsTcp));
  CHECK_TRUE(keepalive->stream() == stream);
  CHECK_TRUE(stream->IsOpen());

  std::shared_ptr<SignalingKeepalive> waiter;
  fixture.RunInLoopSync([&]() {
    auto s = MockStream::Create(fixture.loop());
    SignalingKeepalive::Options options;
    options.interval = 20ms;
    options.max_missed = 1;
    auto created = SignalingKeepalive::Create(fixture.loop(), s,
                                              SignalingTransportKind::kQuic, options);
    CHECK(static_cast<bool>(created));
    if (created) waiter = *created;
  });
  CHECK_TRUE(waiter != nullptr);
  uvpp_test::Cell<int> wait_result{kPending};
  fixture.RunInLoopSync([&]() {
    UVPP_GO(fixture.loop(), WaitKeepaliveTask(waiter, CancelToken{}, &wait_result));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return wait_result.get() != kPending; }, 3s));
  CHECK_EQ(wait_result.get(), UV_ETIMEDOUT);
  CHECK_EQ(waiter->reason(), UV_ETIMEDOUT);
  CHECK_TRUE(waiter->expired(0));
  CHECK_FALSE(waiter->stream()->IsOpen());

  // Wait cancellation leaves the connection healthy and reports ECANCELED.
  std::shared_ptr<SignalingKeepalive> cancellable;
  fixture.RunInLoopSync([&]() {
    SignalingKeepalive::Options options;
    options.interval = 50ms;
    options.max_missed = 5;
    auto created = SignalingKeepalive::Create(
        fixture.loop(), MockStream::Create(fixture.loop()), SignalingTransportKind::kTlsTcp, options);
    CHECK(static_cast<bool>(created));
    if (created) cancellable = *created;
  });
  auto cancel = std::make_shared<CancelSource>(fixture.loop());
  uvpp_test::Cell<int> cancel_result{kPending};
  fixture.RunInLoopSync([&]() {
    UVPP_GO(fixture.loop(), WaitKeepaliveTask(cancellable, cancel->Token(), &cancel_result));
    cancel->Cancel(UV_ECANCELED);
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return cancel_result.get() != kPending; }, 2s));
  CHECK_EQ(cancel_result.get(), UV_ECANCELED);
  CHECK_EQ(cancellable->reason(), 0);
  fixture.RunInLoopSync([&]() {
    SignalingKeepalive::Options bad;
    bad.interval = 0ms;
    CHECK_FALSE(SignalingKeepalive::Create(fixture.loop(), MockStream::Create(), 
                                           SignalingTransportKind::kQuic, bad));
    bad.interval = 10ms;
    bad.max_missed = 0;
    CHECK_FALSE(SignalingKeepalive::Create(fixture.loop(), MockStream::Create(),
                                           SignalingTransportKind::kQuic, bad));
    SignalingKeepalive::Options defaults;
    CHECK_FALSE(SignalingKeepalive::Create(nullptr, MockStream::Create(),
                                           SignalingTransportKind::kQuic, defaults));
  });
}

UVPP_TEST(signaling_transport, default_adapters_respect_compile_flags_and_do_not_allow_plaintext) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  SignalingTransportDialers dialers;
  SignalingEndpoint endpoint = BaseEndpoint("s-default");
  const auto policy = FastPolicy();
  CHECK_FALSE(policy.allow_plaintext);
  fixture.RunInLoopSync([&]() {
    dialers = SignalingTransportDialers::Default(fixture.loop(), policy);
    CHECK_TRUE(static_cast<bool>(dialers.quic));
    CHECK_TRUE(static_cast<bool>(dialers.tls_tcp));
  });
#if !defined(UVPP_HAS_P2P_QUIC) || !UVPP_HAS_P2P_QUIC
  uvpp_test::Cell<int> quic_result{kPending};
  fixture.RunInLoopSync([&]() {
    UVPP_GO(fixture.loop(), InvokeDialFnTask(dialers.quic, endpoint, SignalingTransportKind::kQuic,
                                             &quic_result));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return quic_result.get() != kPending; }, 2s));
  CHECK_EQ(quic_result.get(), UV_ENOTSUP);
#endif
#if !defined(UVPP_HAS_P2P_TCP) || !UVPP_HAS_P2P_TCP
  uvpp_test::Cell<int> tls_result{kPending};
  fixture.RunInLoopSync([&]() {
    UVPP_GO(fixture.loop(), InvokeDialFnTask(dialers.tls_tcp, endpoint,
                                             SignalingTransportKind::kTlsTcp, &tls_result));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return tls_result.get() != kPending; }, 2s));
  CHECK_EQ(tls_result.get(), UV_ENOTSUP);
#endif
}
