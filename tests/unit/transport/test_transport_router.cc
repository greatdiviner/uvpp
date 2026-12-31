// Tests for the v3.52 router/state/metrics/bandwidth layer.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <uvpp/observability/metrics.h>
#include <uvpp/resilience/quality.h>
#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::BandwidthEstimator;
using uvpp::BandwidthEstimatorOptions;
using uvpp::BandwidthSample;
using uvpp::ConnectionState;
using uvpp::ConnectionStateTracker;
using uvpp::Endpoint;
using uvpp::LinkQuality;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::transport::Kind;
using uvpp::transport::Route;
using uvpp::transport::Router;

struct RecordingSink final : uvpp::metrics::MetricSink {
  mutable std::mutex mutex;
  std::map<std::string, double> counters;
  std::map<std::string, double> gauges;
  std::map<std::string, double> histograms;
  std::vector<std::string> events;

  void OnCounter(std::string_view name, double value, std::string_view, std::string_view) override {
    std::lock_guard<std::mutex> lock(mutex);
    counters[std::string(name)] += value;
  }
  void OnGauge(std::string_view name, double value, std::string_view, std::string_view) override {
    std::lock_guard<std::mutex> lock(mutex);
    gauges[std::string(name)] = value;
  }
  void OnHistogram(std::string_view name, double value, std::string_view,
                   std::string_view) override {
    std::lock_guard<std::mutex> lock(mutex);
    histograms[std::string(name)] += value;
  }
  void OnEvent(std::string_view name, std::string_view, std::string_view) override {
    std::lock_guard<std::mutex> lock(mutex);
    events.emplace_back(name);
  }
  double Counter(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = counters.find(name);
    return it == counters.end() ? 0.0 : it->second;
  }
  bool HasEvent(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& event : events) {
      if (event == name) return true;
    }
    return false;
  }
};

struct TeeSink final : uvpp::metrics::MetricSink {
  std::shared_ptr<uvpp::metrics::MetricSink> first;
  std::shared_ptr<uvpp::metrics::MetricSink> second;
  void OnCounter(std::string_view name, double value, std::string_view labels,
                 std::string_view unit) override {
    uvpp::metrics::EmitCounter(first.get(), name, value, labels, unit);
    uvpp::metrics::EmitCounter(second.get(), name, value, labels, unit);
  }
  void OnGauge(std::string_view name, double value, std::string_view labels,
               std::string_view unit) override {
    uvpp::metrics::EmitGauge(first.get(), name, value, labels, unit);
    uvpp::metrics::EmitGauge(second.get(), name, value, labels, unit);
  }
  void OnHistogram(std::string_view name, double value, std::string_view labels,
                   std::string_view unit) override {
    uvpp::metrics::EmitHistogram(first.get(), name, value, labels, unit);
    uvpp::metrics::EmitHistogram(second.get(), name, value, labels, unit);
  }
  void OnEvent(std::string_view name, std::string_view labels, std::string_view detail) override {
    uvpp::metrics::EmitEvent(first.get(), name, labels, detail);
    uvpp::metrics::EmitEvent(second.get(), name, labels, detail);
  }
};

struct StateLog {
  std::mutex mutex;
  std::vector<std::pair<ConnectionState, ConnectionState>> transitions;

  void Attach(uvpp::transport::Options* options) {
    options->on_state_change = [this](ConnectionState from, ConnectionState to,
                                      const std::string&) {
      std::lock_guard<std::mutex> lock(mutex);
      transitions.emplace_back(from, to);
    };
  }
  bool Saw(ConnectionState from, ConnectionState to) {
    std::lock_guard<std::mutex> lock(mutex);
    for (const auto& item : transitions) {
      if (item.first == from && item.second == to) return true;
    }
    return false;
  }
};

Task<void> EchoLine(std::shared_ptr<uvpp::Stream> stream) {
  for (;;) {
    auto line = co_await stream->ReadUntil("\n", 4096);
    if (!line) co_return;
    auto written = co_await stream->Write(*line);
    if (!written) co_return;
  }
}

struct DialOutcome {
  std::atomic<int> done{0};
  int status = 0;
  Kind kind = Kind::kTcp;
  int attempts = 0;
  std::string trail;
  std::string reply;
  uvpp::transport::ConnectionContext context;
};

Task<void> DialAndPing(Router* router, std::vector<Route> routes, DialOutcome* out) {
  auto dialed = co_await router->Dial(std::move(routes));
  if (!dialed) {
    out->status = dialed.error();
    out->done.store(1, std::memory_order_release);
    co_return;
  }
  out->kind = dialed->kind;
  out->attempts = dialed->attempts;
  out->trail = dialed->trail;
  out->context = dialed->context;
  auto written = co_await dialed->stream->Write("ping-router\n");
  if (!written) {
    out->status = written.error();
    out->done.store(1, std::memory_order_release);
    co_return;
  }
  auto line = co_await dialed->stream->ReadUntil("\n", 4096);
  if (!line) {
    out->status = line.error();
    out->done.store(1, std::memory_order_release);
    co_return;
  }
  out->reply = *line;
  dialed->stream->Close();
  out->status = 0;
  out->done.store(1, std::memory_order_release);
}

}  // namespace

// Availability is a compile-time property of the build, not a runtime error: the
// enumerators keep their numeric values, but a transport that was compiled out
// advertises itself as unusable before anything is dialed.
UVPP_TEST(router, compiled_in_matches_the_feature_macros) {
  CHECK_EQ(uvpp::transport::IsCompiledIn(uvpp::transport::Kind::kTcp), true);
  CHECK_EQ(uvpp::transport::IsCompiledIn(uvpp::transport::Kind::kKcp),
           UVPP_HAS_KCP != 0);
  CHECK_EQ(uvpp::transport::IsCompiledIn(uvpp::transport::Kind::kQuic),
           (UVPP_HAS_PICOQUIC || UVPP_HAS_NGTCP2) != 0);
  CHECK_EQ(uvpp::transport::IsCompiledIn(uvpp::transport::Kind::kUdp), true);
}

UVPP_TEST(router, bandwidth_estimator_three_stage_and_callback) {
  BandwidthEstimator estimator;
  std::vector<BandwidthSample> samples;
  estimator.SetOnSample([&samples](const BandwidthSample& sample) { samples.push_back(sample); });

  const std::uint64_t t0 = 1'000'000'000ull;
  estimator.OnSend(12500, t0);
  estimator.OnAck(12500, t0 + 100'000'000ull);  // 100 ms -> 1 Mbit/s
  CHECK_EQ(samples.size(), 1u);
  CHECK_TRUE(samples[0].valid);
  CHECK_TRUE(samples[0].delivered_bytes == 12500u);
  CHECK_TRUE(samples[0].bps > 900'000.0 && samples[0].bps < 1'100'000.0);
  auto estimate = estimator.Estimate(t0 + 150'000'000ull);
  CHECK_TRUE(estimate.valid);
  CHECK_TRUE(estimate.bps > 900'000.0);

  // Past max sample age the old estimate expires.
  estimate = estimator.Estimate(t0 + 20'000'000'000ull);
  CHECK_TRUE(!estimate.valid);

  // A stall resets the interval so idle time is not measured as low bandwidth.
  estimator.Reset();
  estimator.OnSend(1000, t0);
  estimator.OnStall(t0 + 100'000'000ull);
  CHECK_TRUE(estimator.app_limited());
  estimator.OnAck(1000, t0 + 120'000'000ull);  // interval started at 120 ms
  CHECK_EQ(samples.size(), 1u);                 // no new sample yet
  estimator.OnAck(1000, t0 + 180'000'000ull);
  CHECK_EQ(samples.size(), 2u);
  CHECK_TRUE(samples[1].bps > 200'000.0 && samples[1].bps < 350'000.0);
}

UVPP_TEST(router, connection_state_tracker_deduplicates_and_names_states) {
  ConnectionStateTracker tracker;
  CHECK_EQ(std::string(uvpp::ConnectionStateName(ConnectionState::kConnected)), "connected");
  std::vector<std::pair<ConnectionState, ConnectionState>> seen;
  tracker.SetCallback([&seen](ConnectionState from, ConnectionState to, const std::string&) {
    seen.emplace_back(from, to);
  });
  CHECK_TRUE(tracker.Transition(ConnectionState::kConnecting, "dial"));
  CHECK_TRUE(!tracker.Transition(ConnectionState::kConnecting, "again"));
  CHECK_TRUE(tracker.Transition(ConnectionState::kConnected, "ok"));
  CHECK_EQ(seen.size(), 2u);
  CHECK_EQ(static_cast<int>(seen[0].first), static_cast<int>(ConnectionState::kIdle));
  CHECK_EQ(static_cast<int>(seen[0].second), static_cast<int>(ConnectionState::kConnecting));
  CHECK_EQ(static_cast<int>(seen[1].second), static_cast<int>(ConnectionState::kConnected));
}

UVPP_TEST(router, link_quality_on_snapshot_callback) {
  LinkQuality quality;
  int callbacks = 0;
  std::uint64_t seen_packets = 0;
  quality.SetOnSnapshot([&](const uvpp::LinkQualitySnapshot& snapshot) {
    ++callbacks;
    seen_packets = snapshot.packets_sent;
  });
  quality.OnPacketSent(128);
  const auto snapshot = quality.Snapshot();
  CHECK_EQ(callbacks, 1);
  CHECK_EQ(seen_packets, 1u);
  CHECK_EQ(snapshot.packets_sent, 1u);
}

UVPP_TEST(router, tcp_dial_reports_state_metrics_and_writes) {
  LoopThread thread("uvpp.router.tcp");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<uvpp::tcp::Server> server;
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    auto listened = uvpp::tcp::Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), EchoLine);
    if (!listened) return;
    server = *listened;
    port = server->local_endpoint().port();
    UVPP_GO(thread.loop(), server->Serve());
  });
  CHECK_TRUE(server != nullptr);

  uvpp::metrics::Registry registry;
  auto sink = std::make_shared<RecordingSink>();
  auto bridge = std::make_shared<uvpp::metrics::BridgeSink>(&registry);
  auto tee = std::make_shared<TeeSink>();
  tee->first = sink;
  tee->second = bridge;
  StateLog states;
  uvpp::transport::Options options;
  options.connect_timeout = 2s;
  options.sink = tee;
  options.tag = uvpp::transport::ConnectionTag::kClient;
  options.priority = uvpp::transport::TrafficPriority::kHigh;
  options.tenant = "tenant-a";
  states.Attach(&options);
  std::shared_ptr<Router> router;
  thread.RunInLoopSync([&]() {
    auto created = Router::Create(thread.loop(), options);
    if (created) router = *created;
  });
  CHECK_TRUE(router != nullptr);

  DialOutcome outcome;
  const Endpoint target = Endpoint::LoopbackIpv4(port);
  UVPP_GO(thread.loop(), DialAndPing(router.get(), {Route{Kind::kTcp, target}}, &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.load() == 1; }, 10s));
  CHECK_EQ(outcome.status, 0);
  CHECK_EQ(static_cast<int>(outcome.kind), static_cast<int>(Kind::kTcp));
  CHECK_EQ(outcome.attempts, 1);
  CHECK_EQ(outcome.reply, std::string("ping-router\n"));
  CHECK_EQ(static_cast<int>(outcome.context.role),
           static_cast<int>(uvpp::transport::ConnectionRole::kDialed));
  CHECK_EQ(static_cast<int>(outcome.context.tag),
           static_cast<int>(uvpp::transport::ConnectionTag::kClient));
  CHECK_EQ(static_cast<int>(outcome.context.priority),
           static_cast<int>(uvpp::transport::TrafficPriority::kHigh));
  CHECK_EQ(static_cast<int>(outcome.context.transport), static_cast<int>(Kind::kTcp));
  CHECK_EQ(outcome.context.tenant, std::string("tenant-a"));
  CHECK_TRUE(outcome.context.remote.IsIp());
  CHECK_TRUE(outcome.context.remote.ToEndpoint().value() == target);
  CHECK_TRUE(outcome.context.local.valid());
  CHECK_TRUE(outcome.context.Labels().find("tag=client") != std::string::npos);
  CHECK_TRUE(sink->Counter("transport.dial.attempts") >= 1.0);
  CHECK_TRUE(sink->Counter("transport.dial.success") == 1.0);
  CHECK_TRUE(sink->Counter("transport.bytes_written") >= 12.0);
  CHECK_TRUE(sink->HasEvent("transport.closed"));
#if UVPP_HAS_METRICS
  const auto& core = registry.core();
  CHECK_EQ(core.connections_attempts->value(), std::uint64_t{1});
  CHECK_EQ(core.connections_created->value(), std::uint64_t{1});
  CHECK_EQ(core.connections_closed->value(), std::uint64_t{1});
  CHECK_EQ(core.connections_active->value(), std::int64_t{0});
  CHECK_TRUE(core.transport_tx_bytes->value() >= 12);
  CHECK_TRUE(core.transport_rx_bytes->value() >= 12);
#endif
  CHECK_EQ(bridge->stats().unmapped, std::uint64_t{0});
  CHECK_TRUE(states.Saw(ConnectionState::kIdle, ConnectionState::kConnecting));
  CHECK_TRUE(states.Saw(ConnectionState::kConnecting, ConnectionState::kConnected));
  CHECK_TRUE(states.Saw(ConnectionState::kConnected, ConnectionState::kClosing));
  CHECK_TRUE(states.Saw(ConnectionState::kClosing, ConnectionState::kClosed));
  CHECK_EQ(static_cast<int>(router->state()), static_cast<int>(ConnectionState::kClosed));

  thread.RunInLoopSync([&]() { router.reset(); });
  thread.RunInLoopSync([&]() {
    if (server) server->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(router, fallback_from_closed_port_to_listening_route) {
  LoopThread thread("uvpp.router.fallback");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<uvpp::tcp::Server> server;
  unsigned short live_port = 0;
  unsigned short dead_port = 0;
  thread.RunInLoopSync([&]() {
    auto listened = uvpp::tcp::Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), EchoLine);
    if (!listened) return;
    server = *listened;
    live_port = server->local_endpoint().port();
    auto dead_listener = uvpp::TcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0));
    if (dead_listener) {
      dead_port = (*dead_listener)->local_endpoint().port();
      (*dead_listener)->Close();
    }
    UVPP_GO(thread.loop(), server->Serve());
  });
  CHECK_TRUE(server != nullptr && live_port != 0 && dead_port != 0);

  auto sink = std::make_shared<RecordingSink>();
  StateLog states;
  uvpp::transport::Options options;
  options.fallback = true;
  options.connect_timeout = 2s;
  options.sink = sink;
  states.Attach(&options);
  std::shared_ptr<Router> router;
  thread.RunInLoopSync([&]() {
    auto created = Router::Create(thread.loop(), options);
    if (created) router = *created;
  });

  DialOutcome outcome;
  UVPP_GO(thread.loop(),
          DialAndPing(router.get(),
                      {Route{Kind::kTcp, Endpoint::LoopbackIpv4(dead_port)},
                       Route{Kind::kTcp, Endpoint::LoopbackIpv4(live_port)}},
                      &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.load() == 1; }, 10s));
  CHECK_EQ(outcome.status, 0);
  CHECK_EQ(outcome.attempts, 2);
  CHECK_EQ(outcome.reply, std::string("ping-router\n"));
  CHECK_TRUE(outcome.trail.find("tcp:") != std::string::npos);
  CHECK_TRUE(router->stats().fallbacks == 1u);
  CHECK_TRUE(sink->Counter("transport.dial.failures") == 1.0);
  CHECK_TRUE(states.Saw(ConnectionState::kConnecting, ConnectionState::kDegraded));

  thread.RunInLoopSync([&]() { router.reset(); });
  thread.RunInLoopSync([&]() {
    if (server) server->Close();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(router, fallback_disabled_stops_at_first_failure) {
  LoopThread thread("uvpp.router.nofallback");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<uvpp::tcp::Server> server;
  unsigned short live_port = 0;
  unsigned short dead_port = 0;
  thread.RunInLoopSync([&]() {
    auto listened = uvpp::tcp::Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), EchoLine);
    if (!listened) return;
    server = *listened;
    live_port = server->local_endpoint().port();
    auto dead_listener = uvpp::TcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0));
    if (dead_listener) {
      dead_port = (*dead_listener)->local_endpoint().port();
      (*dead_listener)->Close();
    }
    UVPP_GO(thread.loop(), server->Serve());
  });
  CHECK_TRUE(server != nullptr);

  uvpp::transport::Options options;
  options.fallback = false;
  options.connect_timeout = 2s;
  std::shared_ptr<Router> router;
  thread.RunInLoopSync([&]() {
    auto created = Router::Create(thread.loop(), options);
    if (created) router = *created;
  });
  DialOutcome outcome;
  UVPP_GO(thread.loop(),
          DialAndPing(router.get(),
                      {Route{Kind::kTcp, Endpoint::LoopbackIpv4(dead_port)},
                       Route{Kind::kTcp, Endpoint::LoopbackIpv4(live_port)}},
                      &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.load() == 1; }, 10s));
  CHECK_TRUE(outcome.status < 0);
  CHECK_EQ(outcome.attempts, 0);
  CHECK_EQ(router->stats().attempts, 1u);
  CHECK_EQ(static_cast<int>(router->state()), static_cast<int>(ConnectionState::kFailed));

  thread.RunInLoopSync([&]() { router.reset(); });
  thread.RunInLoopSync([&]() {
    if (server) server->Close();
  });
  thread.Stop();
  thread.Join();
}

#if UVPP_HAS_KCP
UVPP_TEST(router, same_message_over_tcp_and_kcp_without_caller_changes) {
  LoopThread thread("uvpp.router.tcpkcp");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<uvpp::tcp::Server> tcp_server;
  std::shared_ptr<uvpp::kcp::Server> kcp_server;
  unsigned short port = 0;
  thread.RunInLoopSync([&]() {
    auto tcp = uvpp::tcp::Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(0), EchoLine);
    if (!tcp) return;
    tcp_server = *tcp;
    port = tcp_server->local_endpoint().port();
    auto kcp = uvpp::kcp::Server::Listen(thread.loop(), Endpoint::LoopbackIpv4(port), EchoLine);
    if (kcp) kcp_server = *kcp;
    UVPP_GO(thread.loop(), tcp_server->Serve());
    if (kcp_server) UVPP_GO(thread.loop(), kcp_server->Serve());
  });
  CHECK_TRUE(tcp_server != nullptr);
  CHECK_TRUE(kcp_server != nullptr);

  uvpp::transport::Options options;
  options.connect_timeout = 2s;
  std::shared_ptr<Router> router;
  thread.RunInLoopSync([&]() {
    auto created = Router::Create(thread.loop(), options);
    if (created) router = *created;
  });
  const Endpoint target = Endpoint::LoopbackIpv4(port);

  DialOutcome tcp_outcome;
  UVPP_GO(thread.loop(), DialAndPing(router.get(), {Route{Kind::kTcp, target}}, &tcp_outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return tcp_outcome.done.load() == 1; }, 10s));
  CHECK_EQ(tcp_outcome.status, 0);
  CHECK_EQ(static_cast<int>(tcp_outcome.kind), static_cast<int>(Kind::kTcp));
  CHECK_EQ(tcp_outcome.reply, std::string("ping-router\n"));

  DialOutcome kcp_outcome;
  UVPP_GO(thread.loop(), DialAndPing(router.get(), {Route{Kind::kKcp, target}}, &kcp_outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return kcp_outcome.done.load() == 1; }, 10s));
  CHECK_EQ(kcp_outcome.status, 0);
  CHECK_EQ(static_cast<int>(kcp_outcome.kind), static_cast<int>(Kind::kKcp));
  CHECK_EQ(kcp_outcome.reply, std::string("ping-router\n"));

  thread.RunInLoopSync([&]() { router.reset(); });
  thread.RunInLoopSync([&]() {
    if (tcp_server) tcp_server->Close();
    if (kcp_server) kcp_server->Close();
  });
  thread.Stop();
  thread.Join();
}
#endif  // UVPP_HAS_KCP
