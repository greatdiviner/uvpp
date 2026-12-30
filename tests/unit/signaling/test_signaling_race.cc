// L5 signaling race alignment: two-stage ranking (t1+t2), champion-only
// Register, fallback order, circuit breaker and good-horse probes.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Error;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
using namespace uvpp::signaling;

Endpoint EndpointFor(unsigned short port) {
  Endpoint endpoint;
  Endpoint::ParseIpv4("203.0.113.9", port, &endpoint);
  return endpoint;
}

SignalingRaceCandidate Candidate(const std::string& id, unsigned short port = 443) {
  SignalingRaceCandidate candidate;
  candidate.candidate_id = id;
  candidate.transport = SignalingTransportKind::kTlsTcp;
  candidate.endpoint.server_id = "server-" + id;
  candidate.endpoint.quic_endpoint = EndpointFor(static_cast<unsigned short>(port + 4000));
  candidate.endpoint.tls_endpoint = EndpointFor(port);
  candidate.endpoint.server_name = "signal.example";
  candidate.endpoint.alpn = "uvpp-signal";
  candidate.endpoint.verify_peer = true;
  return candidate;
}

SignalingRacePolicy FastPolicy() {
  SignalingRacePolicy policy;
  policy.connect_timeout = 500ms;
  policy.handshake_timeout = 500ms;
  policy.register_timeout = 500ms;
  policy.race_collect_window = 200ms;
  policy.max_race_candidates = 4;
  policy.circuit_breaker_failure_threshold = 5;
  policy.circuit_breaker_window = 30000ms;
  policy.circuit_breaker_half_open_after = 30000ms;
  policy.good_horse_consecutive_wins = 3;
  policy.good_horse_improvement_ratio = 0.8;
  policy.good_horse_sample_window = 16;
  policy.keepalive_interval = 1000ms;
  policy.keepalive_max_missed = 3;
  return policy;
}

class LoopFixture {
 public:
  LoopFixture() : thread_("uvpp.signaling.race") {}
  int Start() { return thread_.Start(); }
  uvpp::Loop* loop() const noexcept { return thread_.loop(); }
  void RunInLoopSync(const std::function<void()>& fn) { thread_.RunInLoopSync(fn); }

 private:
  LoopThread thread_;
};

struct ConnectOutcome {
  uvpp_test::Cell<int> done{0};
  int error = 0;
  std::optional<SignalingRaceResult> result;
};

struct ProbeOutcome {
  uvpp_test::Cell<int> done{0};
  int error = 0;
  std::optional<SignalingRaceProbeResult> result;
};

Task<void> RunConnectTask(std::shared_ptr<SignalingRaceClient> client,
                          std::vector<SignalingRaceCandidate> candidates,
                          wire::RegisterRequest request, ConnectOutcome* outcome) {
  auto result = co_await client->Connect(std::move(candidates), std::move(request), uvpp::CancelToken{});
  if (result) {
    outcome->result = std::move(*result);
    outcome->error = 0;
  } else {
    outcome->error = result.error();
  }
  outcome->done = 1;
}

Task<void> RunProbeTask(std::shared_ptr<SignalingRaceClient> client,
                        std::vector<SignalingRaceCandidate> candidates, ProbeOutcome* outcome) {
  auto result = co_await client->ProbeGoodHorse(std::move(candidates), uvpp::CancelToken{});
  if (result) {
    outcome->result = std::move(*result);
    outcome->error = 0;
  } else {
    outcome->error = result.error();
  }
  outcome->done = 1;
}

const SignalingRaceAttempt* FindAttempt(const SignalingRaceResult& result,
                                        const std::string& candidate_id) {
  for (const auto& attempt : result.attempts) {
    if (attempt.candidate_id == candidate_id) return &attempt;
  }
  return nullptr;
}

const SignalingRaceProbeOutcome* FindProbe(const SignalingRaceProbeResult& result,
                                           const std::string& candidate_id) {
  for (const auto& outcome : result.outcomes) {
    if (outcome.candidate_id == candidate_id) return &outcome;
  }
  return nullptr;
}

}  // namespace

UVPP_TEST(signaling_race, circuit_breaker_threshold_window_half_open) {
  SignalingCircuitBreaker breaker(5, 30000ms, 30000ms);
  CHECK_TRUE(breaker.Allow("a", 0));
  for (std::uint64_t i = 1; i <= 4; ++i) {
    breaker.OnFailure("a", i * 1000);
    CHECK(breaker.StateOf("a", i * 1000) == SignalingCircuitBreaker::State::kClosed);
  }
  CHECK_TRUE(breaker.Allow("a", 5000));
  breaker.OnFailure("a", 5000);
  CHECK(breaker.StateOf("a", 5000) == SignalingCircuitBreaker::State::kOpen);
  CHECK_FALSE(breaker.Allow("a", 34999));
  // Cooldown elapsed: exactly one half-open trial is allowed.
  CHECK_TRUE(breaker.Allow("a", 35000));
  CHECK(breaker.StateOf("a", 35000) == SignalingCircuitBreaker::State::kHalfOpen);
  CHECK_FALSE(breaker.Allow("a", 35000));
  breaker.OnSuccess("a", 35001);
  CHECK(breaker.StateOf("a", 35001) == SignalingCircuitBreaker::State::kClosed);
  CHECK_TRUE(breaker.Allow("a", 35002));

  // Sliding window: failures older than 30 s are pruned before counting.
  SignalingCircuitBreaker windowed(5, 30000ms, 30000ms);
  CHECK_TRUE(windowed.Allow("b", 0));
  for (std::uint64_t i = 0; i < 4; ++i) windowed.OnFailure("b", i * 1000);
  windowed.OnFailure("b", 40000);
  CHECK(windowed.StateOf("b", 40000) == SignalingCircuitBreaker::State::kClosed);
  for (std::uint64_t i = 1; i <= 3; ++i) windowed.OnFailure("b", 40000 + i * 1000);
  CHECK(windowed.StateOf("b", 43000) == SignalingCircuitBreaker::State::kClosed);
  windowed.OnFailure("b", 44000);
  CHECK(windowed.StateOf("b", 44000) == SignalingCircuitBreaker::State::kOpen);

  // A failed half-open trial re-opens for another full cooldown.
  SignalingCircuitBreaker half(1, 30000ms, 100ms);
  CHECK_TRUE(half.Allow("c", 0));
  half.OnFailure("c", 0);
  CHECK_FALSE(half.Allow("c", 99));
  CHECK_TRUE(half.Allow("c", 100));
  CHECK_FALSE(half.Allow("c", 100));
  half.OnFailure("c", 100);
  CHECK_FALSE(half.Allow("c", 199));
  CHECK_TRUE(half.Allow("c", 200));
  half.OnSuccess("c", 201);
  CHECK_TRUE(half.Allow("c", 202));
}

UVPP_TEST(signaling_race, create_and_candidate_validation) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  fixture.RunInLoopSync([&]() {
    auto policy = FastPolicy();
    SignalingRaceClientOptions options;
    options.dialers.quic = [](const SignalingEndpoint&, SignalingTransportKind, uvpp::CancelToken)
        -> Task<Result<std::shared_ptr<Stream>>> {
      co_return std::shared_ptr<Stream>(MockStream::Create());
    };
    options.dialers.tls_tcp = options.dialers.quic;
    // defer ensure options copied; fine.

    CHECK_FALSE(SignalingRaceClient::Create(nullptr, policy, options));
    {
      auto broken = policy;
      broken.handshake_timeout = 0ms;
      CHECK_FALSE(SignalingRaceClient::Create(fixture.loop(), broken, options));
      broken = policy;
      broken.register_timeout = 0ms;
      CHECK_FALSE(SignalingRaceClient::Create(fixture.loop(), broken, options));
      broken = policy;
      broken.max_race_candidates = 0;
      CHECK_FALSE(SignalingRaceClient::Create(fixture.loop(), broken, options));
      broken = policy;
      broken.circuit_breaker_failure_threshold = 0;
      CHECK_FALSE(SignalingRaceClient::Create(fixture.loop(), broken, options));
      broken = policy;
      broken.good_horse_improvement_ratio = 1.0;
      CHECK_FALSE(SignalingRaceClient::Create(fixture.loop(), broken, options));
      broken = policy;
      broken.good_horse_consecutive_wins = 0;
      CHECK_FALSE(SignalingRaceClient::Create(fixture.loop(), broken, options));
      broken = policy;
      broken.good_horse_sample_window = 0;
      CHECK_FALSE(SignalingRaceClient::Create(fixture.loop(), broken, options));
    }
    auto created = SignalingRaceClient::Create(fixture.loop(), policy, options);
    CHECK_TRUE(static_cast<bool>(created));
  });

  std::shared_ptr<SignalingRaceClient> client;
  fixture.RunInLoopSync([&]() {
    SignalingRaceClientOptions options;
    options.dialers.tls_tcp = [](const SignalingEndpoint&, SignalingTransportKind, uvpp::CancelToken)
        -> Task<Result<std::shared_ptr<Stream>>> {
      co_return std::shared_ptr<Stream>(MockStream::Create());
    };
    auto created = SignalingRaceClient::Create(fixture.loop(), FastPolicy(), options);
    CHECK_TRUE(static_cast<bool>(created));
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  ConnectOutcome empty;
  fixture.RunInLoopSync([&]() {
    UVPP_GO(fixture.loop(), RunConnectTask(client, {}, wire::RegisterRequest{}, &empty));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return empty.done.get() == 1; }, 2s));
  CHECK_EQ(empty.error, UV_EINVAL);

  ConnectOutcome duplicate;
  fixture.RunInLoopSync([&]() {
    auto candidates = std::vector<SignalingRaceCandidate>{Candidate("a"), Candidate("a", 444)};
    UVPP_GO(fixture.loop(),
            RunConnectTask(client, std::move(candidates), wire::RegisterRequest{}, &duplicate));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return duplicate.done.get() == 1; }, 2s));
  CHECK_EQ(duplicate.error, UV_EINVAL);

  ConnectOutcome browser;
  fixture.RunInLoopSync([&]() {
    auto candidate = Candidate("ws");
    candidate.transport = SignalingTransportKind::kTlsWs;
    UVPP_GO(fixture.loop(), RunConnectTask(client, {candidate}, wire::RegisterRequest{}, &browser));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return browser.done.get() == 1; }, 2s));
  CHECK_EQ(browser.error, UV_EINVAL);

  ConnectOutcome bad_endpoint;
  fixture.RunInLoopSync([&]() {
    auto candidate = Candidate("bad");
    candidate.endpoint.tls_endpoint = Endpoint{};
    UVPP_GO(fixture.loop(),
            RunConnectTask(client, {candidate}, wire::RegisterRequest{}, &bad_endpoint));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return bad_endpoint.done.get() == 1; }, 2s));
  CHECK_EQ(bad_endpoint.error, UV_EINVAL);
}

UVPP_TEST(signaling_race, ranks_t1_plus_t2_champion_only_registers) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto streams = std::make_shared<std::map<std::string, std::shared_ptr<Stream>>>();
  auto register_calls = std::make_shared<std::vector<std::string>>();

  auto dial = [streams](const SignalingEndpoint& endpoint, SignalingTransportKind,
                        uvpp::CancelToken token) -> Task<Result<std::shared_ptr<Stream>>> {
    int delay = 0;
    if (endpoint.server_id == "server-a") delay = 10;
    if (endpoint.server_id == "server-b") delay = 4;
    if (endpoint.server_id == "server-c") delay = 14;
    if (delay > 0) {
      auto slept = co_await uvpp::SleepFor(std::chrono::milliseconds(delay), token);
      if (!slept) co_return Error(slept.error());
    }
    std::shared_ptr<Stream> stream = MockStream::Create();
    (*streams)[endpoint.server_id] = stream;
    co_return stream;
  };

  auto handshake = [](const SignalingRaceCandidate& candidate, Stream&,
                      uvpp::CancelToken token) -> Task<Result<wire::HandshakeResponse>> {
    int delay = 0;
    if (candidate.candidate_id == "a") delay = 70;
    if (candidate.candidate_id == "b") delay = 10;
    if (candidate.candidate_id == "c") delay = 40;
    if (delay > 0) {
      auto slept = co_await uvpp::SleepFor(std::chrono::milliseconds(delay), token);
      if (!slept) co_return Error(slept.error());
    }
    wire::HandshakeResponse response;
    response.server_version = 1;
    co_return response;
  };

  auto register_fn = [register_calls](const SignalingRaceCandidate& candidate, Stream&,
                                      const wire::HandshakeResponse&,
                                      const wire::RegisterRequest&,
                                      uvpp::CancelToken) -> Task<Result<wire::RegisterResponse>> {
    register_calls->push_back(candidate.candidate_id);
    wire::RegisterResponse response;
    response.session_id = 42;
    co_return response;
  };

  std::shared_ptr<SignalingRaceClient> client;
  fixture.RunInLoopSync([&]() {
    SignalingRaceClientOptions options;
    options.dialers.tls_tcp = dial;
    options.handshake = handshake;
    options.register_fn = register_fn;
    auto created = SignalingRaceClient::Create(fixture.loop(), FastPolicy(), options);
    CHECK_TRUE(static_cast<bool>(created));
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  ConnectOutcome outcome;
  fixture.RunInLoopSync([&]() {
    auto candidates = std::vector<SignalingRaceCandidate>{Candidate("a"), Candidate("b"),
                                                         Candidate("c")};
    wire::RegisterRequest request;
    request.peer_id = "peer";
    UVPP_GO(fixture.loop(),
            RunConnectTask(client, std::move(candidates), std::move(request), &outcome));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.get() == 1; }, 5s));
  CHECK_EQ(outcome.error, 0);
  CHECK_TRUE(outcome.result.has_value());
  if (!outcome.result) return;
  const auto& result = *outcome.result;
  CHECK_EQ(result.candidate.candidate_id, std::string("b"));
  CHECK_EQ(result.metrics.race_ms, result.metrics.t1_ms + result.metrics.t2_ms);
  CHECK_EQ(result.metrics.total_ms, result.metrics.race_ms + result.metrics.t3_ms);
  CHECK(result.connection.kind == SignalingTransportKind::kTlsTcp);
  CHECK_TRUE(result.connection.stream != nullptr);
  CHECK_TRUE(result.connection.stream->IsOpen());
  CHECK_EQ(result.fallbacks_tried, std::uint32_t{0});
  CHECK_EQ(register_calls->size(), std::size_t{1});
  CHECK_EQ((*register_calls)[0], std::string("b"));
  const auto* a = FindAttempt(result, "a");
  const auto* b = FindAttempt(result, "b");
  const auto* c = FindAttempt(result, "c");
  CHECK_TRUE(a != nullptr && b != nullptr && c != nullptr);
  if (a && b && c) {
    CHECK(a->handshake_ok && !a->register_attempted);
    CHECK(b->handshake_ok && b->register_attempted && b->register_ok);
    CHECK(c->handshake_ok && !c->register_attempted);
    CHECK_EQ(a->race_ms, a->t1_ms + a->t2_ms);
    CHECK_EQ(c->race_ms, c->t1_ms + c->t2_ms);
    CHECK(b->race_ms < a->race_ms);
    CHECK(b->race_ms < c->race_ms);
    CHECK_EQ(b->race_ms, result.metrics.race_ms);
    CHECK_EQ(a->error, 0);
    CHECK_EQ(c->error, 0);
  }
  CHECK_TRUE((*streams)["server-a"]->IsOpen() == false);
  CHECK_TRUE((*streams)["server-c"]->IsOpen() == false);
  CHECK_TRUE((*streams)["server-b"]->IsOpen() == true);
  fixture.RunInLoopSync([&]() {
    CHECK_EQ(client->stats().races, std::uint64_t{1});
    CHECK_EQ(client->stats().handshakes_ok, std::uint64_t{3});
    CHECK_EQ(client->stats().register_attempts, std::uint64_t{1});
    CHECK_EQ(client->stats().register_successes, std::uint64_t{1});
    CHECK_EQ(client->stats().losing_streams_closed, std::uint64_t{2});
  });
}

UVPP_TEST(signaling_race, champion_register_failure_falls_back_in_race_order) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto streams = std::make_shared<std::map<std::string, std::shared_ptr<Stream>>>();
  auto register_calls = std::make_shared<std::vector<std::string>>();

  auto dial = [streams](const SignalingEndpoint& endpoint, SignalingTransportKind,
                        uvpp::CancelToken) -> Task<Result<std::shared_ptr<Stream>>> {
    std::shared_ptr<Stream> stream = MockStream::Create();
    (*streams)[endpoint.server_id] = stream;
    co_return stream;
  };
  auto handshake = [](const SignalingRaceCandidate& candidate, Stream&,
                      uvpp::CancelToken token) -> Task<Result<wire::HandshakeResponse>> {
    int delay = candidate.candidate_id == "a" ? 3 : (candidate.candidate_id == "b" ? 25 : 90);
    auto slept = co_await uvpp::SleepFor(std::chrono::milliseconds(delay), token);
    if (!slept) co_return Error(slept.error());
    wire::HandshakeResponse response;
    response.server_version = 1;
    co_return response;
  };
  auto register_fn = [register_calls](const SignalingRaceCandidate& candidate, Stream&,
                                      const wire::HandshakeResponse&,
                                      const wire::RegisterRequest&,
                                      uvpp::CancelToken) -> Task<Result<wire::RegisterResponse>> {
    register_calls->push_back(candidate.candidate_id);
    if (candidate.candidate_id == "a") co_return Error(UV_EACCES);
    wire::RegisterResponse response;
    response.session_id = 7;
    co_return response;
  };

  std::shared_ptr<SignalingRaceClient> client;
  fixture.RunInLoopSync([&]() {
    SignalingRaceClientOptions options;
    options.dialers.tls_tcp = dial;
    options.handshake = handshake;
    options.register_fn = register_fn;
    auto created = SignalingRaceClient::Create(fixture.loop(), FastPolicy(), options);
    CHECK_TRUE(static_cast<bool>(created));
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  ConnectOutcome outcome;
  fixture.RunInLoopSync([&]() {
    auto candidates = std::vector<SignalingRaceCandidate>{Candidate("a"), Candidate("b"),
                                                         Candidate("c")};
    UVPP_GO(fixture.loop(),
            RunConnectTask(client, std::move(candidates), wire::RegisterRequest{}, &outcome));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.get() == 1; }, 5s));
  CHECK_EQ(outcome.error, 0);
  CHECK_TRUE(outcome.result.has_value());
  if (!outcome.result) return;
  const auto& result = *outcome.result;
  CHECK_EQ(result.candidate.candidate_id, std::string("b"));
  CHECK_EQ(result.fallbacks_tried, std::uint32_t{1});
  CHECK_EQ(register_calls->size(), std::size_t{2});
  if (register_calls->size() == 2) {
    CHECK_EQ((*register_calls)[0], std::string("a"));
    CHECK_EQ((*register_calls)[1], std::string("b"));
  }
  const auto* a = FindAttempt(result, "a");
  const auto* b = FindAttempt(result, "b");
  const auto* c = FindAttempt(result, "c");
  CHECK_TRUE(a != nullptr && b != nullptr && c != nullptr);
  if (a && b && c) {
    CHECK(a->register_attempted && !a->register_ok);
    CHECK(a->failure_stage == SignalingRaceStage::kRegister);
    CHECK_EQ(a->error, UV_EACCES);
    CHECK(b->register_attempted && b->register_ok);
    CHECK_FALSE(c->register_attempted);
  }
  CHECK_FALSE((*streams)["server-a"]->IsOpen());
  CHECK_TRUE((*streams)["server-b"]->IsOpen());
  CHECK_FALSE((*streams)["server-c"]->IsOpen());

  // All candidates fail Register -> error and every stream is closed.
  SignalingRaceClientOptions failing_options;
  failing_options.dialers.tls_tcp = dial;
  failing_options.handshake = [](const SignalingRaceCandidate&, Stream&,
                                 uvpp::CancelToken) -> Task<Result<wire::HandshakeResponse>> {
    wire::HandshakeResponse response;
    response.server_version = 1;
    co_return response;
  };
  auto failing_calls = std::make_shared<std::atomic<int>>(0);
  failing_options.register_fn = [failing_calls](const SignalingRaceCandidate&, Stream&,
                                                const wire::HandshakeResponse&,
                                                const wire::RegisterRequest&,
                                                uvpp::CancelToken)
      -> Task<Result<wire::RegisterResponse>> {
    failing_calls->fetch_add(1);
    co_return Error(UV_EACCES);
  };
  std::shared_ptr<SignalingRaceClient> failing;
  fixture.RunInLoopSync([&]() {
    auto created = SignalingRaceClient::Create(fixture.loop(), FastPolicy(), failing_options);
    CHECK_TRUE(static_cast<bool>(created));
    if (created) failing = *created;
  });
  ConnectOutcome failed;
  fixture.RunInLoopSync([&]() {
    UVPP_GO(fixture.loop(),
            RunConnectTask(failing, {Candidate("d"), Candidate("e")}, wire::RegisterRequest{},
                           &failed));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return failed.done.get() == 1; }, 5s));
  CHECK_EQ(failed.error, UV_EACCES);
  CHECK_FALSE(failed.result.has_value());
  CHECK_EQ(failing_calls->load(), 2);
  CHECK_FALSE((*streams)["server-d"]->IsOpen());
  CHECK_FALSE((*streams)["server-e"]->IsOpen());
}

UVPP_TEST(signaling_race, circuit_open_skips_candidate_and_half_open_recovers) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto policy = FastPolicy();
  policy.circuit_breaker_failure_threshold = 2;
  policy.circuit_breaker_half_open_after = 80ms;
  auto a = Candidate("a");
  auto b = Candidate("b", 444);
  auto dial_calls = std::make_shared<std::map<std::string, int>>();

  SignalingRaceClientOptions options;
  options.dialers.tls_tcp = [dial_calls](const SignalingEndpoint& endpoint, SignalingTransportKind,
                                         uvpp::CancelToken) -> Task<Result<std::shared_ptr<Stream>>> {
    (*dial_calls)[endpoint.server_id]++;
    co_return std::shared_ptr<Stream>(MockStream::Create());
  };
  options.handshake = [](const SignalingRaceCandidate&, Stream&,
                         uvpp::CancelToken) -> Task<Result<wire::HandshakeResponse>> {
    wire::HandshakeResponse response;
    response.server_version = 1;
    co_return response;
  };
  options.register_fn = [](const SignalingRaceCandidate&, Stream&, const wire::HandshakeResponse&,
                           const wire::RegisterRequest&,
                           uvpp::CancelToken) -> Task<Result<wire::RegisterResponse>> {
    wire::RegisterResponse response;
    response.session_id = 1;
    co_return response;
  };

  std::shared_ptr<SignalingRaceClient> client;
  fixture.RunInLoopSync([&]() {
    auto created = SignalingRaceClient::Create(fixture.loop(), policy, options);
    CHECK_TRUE(static_cast<bool>(created));
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  const std::string key_a = SignalingRaceCandidateKey(a);
  fixture.RunInLoopSync([&]() {
    const std::uint64_t now = uvpp::MonotonicNanos() / 1'000'000ull;
    client->circuit_breaker().OnFailure(key_a, now);
    client->circuit_breaker().OnFailure(key_a, now);
    CHECK(client->circuit_breaker().StateOf(key_a, now) ==
          SignalingCircuitBreaker::State::kOpen);
  });

  ConnectOutcome skipped;
  fixture.RunInLoopSync([&]() {
    UVPP_GO(fixture.loop(),
            RunConnectTask(client, {a, b}, wire::RegisterRequest{}, &skipped));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return skipped.done.get() == 1; }, 3s));
  CHECK_EQ(skipped.error, 0);
  CHECK_TRUE(skipped.result.has_value());
  if (skipped.result) {
    CHECK_EQ(skipped.result->candidate.candidate_id, std::string("b"));
    const auto* attempt_a = FindAttempt(*skipped.result, "a");
    CHECK_TRUE(attempt_a != nullptr);
    if (attempt_a) {
      CHECK(attempt_a->failure_stage == SignalingRaceStage::kCircuitOpen);
      CHECK_EQ(attempt_a->error, UV_EAGAIN);
    }
  }
  CHECK_EQ((*dial_calls)["server-a"], 0);
  CHECK_EQ((*dial_calls)["server-b"], 1);

  std::this_thread::sleep_for(120ms);
  ConnectOutcome recovered;
  fixture.RunInLoopSync([&]() {
    UVPP_GO(fixture.loop(), RunConnectTask(client, {a}, wire::RegisterRequest{}, &recovered));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return recovered.done.get() == 1; }, 3s));
  CHECK_EQ(recovered.error, 0);
  CHECK_TRUE(recovered.result.has_value());
  if (recovered.result) {
    CHECK_EQ(recovered.result->candidate.candidate_id, std::string("a"));
  }
  CHECK_EQ((*dial_calls)["server-a"], 1);
  fixture.RunInLoopSync([&]() {
    CHECK_EQ(client->stats().circuit_open_rejects, std::uint64_t{1});
    CHECK_EQ(client->stats().circuit_half_open_probes, std::uint64_t{1});
    const std::uint64_t now = uvpp::MonotonicNanos() / 1'000'000ull;
    CHECK(client->circuit_breaker().StateOf(key_a, now) ==
          SignalingCircuitBreaker::State::kClosed);
  });
}

UVPP_TEST(signaling_race, good_horse_probe_never_registers_and_switches_after_three) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);

  auto policy = FastPolicy();
  policy.race_collect_window = 100ms;
  policy.good_horse_consecutive_wins = 3;
  policy.good_horse_improvement_ratio = 0.8;

  auto streams = std::make_shared<std::map<std::string, std::shared_ptr<Stream>>>();
  auto register_calls = std::make_shared<std::atomic<int>>(0);

  SignalingRaceClientOptions options;
  options.dialers.tls_tcp = [streams](const SignalingEndpoint& endpoint, SignalingTransportKind,
                                      uvpp::CancelToken token) -> Task<Result<std::shared_ptr<Stream>>> {
    int delay = endpoint.server_id == "server-a" ? 10 : 2;
    if (delay > 0) {
      auto slept = co_await uvpp::SleepFor(std::chrono::milliseconds(delay), token);
      if (!slept) co_return Error(slept.error());
    }
    std::shared_ptr<Stream> stream = MockStream::Create();
    (*streams)[endpoint.server_id] = stream;
    co_return stream;
  };
  options.handshake = [](const SignalingRaceCandidate& candidate, Stream&,
                         uvpp::CancelToken token) -> Task<Result<wire::HandshakeResponse>> {
    int delay = 50;
    if (candidate.candidate_id == "b") delay = 6;
    if (candidate.candidate_id == "c") delay = 60;
    auto slept = co_await uvpp::SleepFor(std::chrono::milliseconds(delay), token);
    if (!slept) co_return Error(slept.error());
    wire::HandshakeResponse response;
    response.server_version = 1;
    co_return response;
  };
  options.register_fn = [register_calls](const SignalingRaceCandidate&, Stream&,
                                         const wire::HandshakeResponse&,
                                         const wire::RegisterRequest&,
                                         uvpp::CancelToken)
      -> Task<Result<wire::RegisterResponse>> {
    register_calls->fetch_add(1);
    wire::RegisterResponse response;
    response.session_id = 3;
    co_return response;
  };

  std::shared_ptr<SignalingRaceClient> client;
  fixture.RunInLoopSync([&]() {
    auto created = SignalingRaceClient::Create(fixture.loop(), policy, options);
    CHECK_TRUE(static_cast<bool>(created));
    if (created) client = *created;
  });
  CHECK_TRUE(client != nullptr);

  ConnectOutcome connected;
  fixture.RunInLoopSync([&]() {
    UVPP_GO(fixture.loop(),
            RunConnectTask(client, {Candidate("a")}, wire::RegisterRequest{}, &connected));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connected.done.get() == 1; }, 3s));
  CHECK_EQ(connected.error, 0);
  CHECK_EQ(register_calls->load(), 1);
  const std::string key_a = SignalingRaceCandidateKey(Candidate("a"));
  const std::string key_b = SignalingRaceCandidateKey(Candidate("b", 443));
  CHECK_EQ(client->champion_candidate_key(), key_a);

  for (int round = 1; round <= 3; ++round) {
    ProbeOutcome probe;
    fixture.RunInLoopSync([&]() {
      UVPP_GO(fixture.loop(), RunProbeTask(client, {Candidate("b")}, &probe));
    });
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return probe.done.get() == 1; }, 3s));
    CHECK_EQ(probe.error, 0);
    CHECK_TRUE(probe.result.has_value());
    if (probe.result) {
      const auto* b = FindProbe(*probe.result, "b");
      CHECK_TRUE(b != nullptr);
      if (b) {
        CHECK(b->handshake_ok);
        CHECK_EQ(b->race_ms, b->t1_ms + b->t2_ms);
        CHECK(b->candidate_p95_ms < b->champion_p95_ms);
        CHECK_EQ(b->consecutive_better, static_cast<std::uint32_t>(round));
        CHECK_EQ(b->should_switch, round == 3);
      }
    }
    CHECK_EQ(register_calls->load(), 1);
  }
  CHECK_EQ(client->preferred_candidate_key(), key_b);
  CHECK_FALSE((*streams)["server-b"]->IsOpen());
  fixture.RunInLoopSync([&]() {
    CHECK_EQ(client->stats().good_horse_probes, std::uint64_t{3});
    CHECK_EQ(client->stats().good_horse_switches, std::uint64_t{1});
    CHECK_EQ(client->stats().register_attempts, std::uint64_t{1});
  });

  // A slower challenger does not switch and does not disturb the champion.
  ProbeOutcome slow;
  fixture.RunInLoopSync([&]() {
    UVPP_GO(fixture.loop(), RunProbeTask(client, {Candidate("c")}, &slow));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return slow.done.get() == 1; }, 3s));
  CHECK_EQ(slow.error, 0);
  if (slow.result) {
    const auto* c = FindProbe(*slow.result, "c");
    CHECK_TRUE(c != nullptr);
    if (c) CHECK_FALSE(c->should_switch);
  }
  CHECK_EQ(register_calls->load(), 1);
  CHECK_EQ(client->preferred_candidate_key(), key_b);
}
