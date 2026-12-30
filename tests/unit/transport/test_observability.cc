// v3.74: tagged metrics framework + cross-scenario observability.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/core/loop_thread.h>
#include <uvpp/observability/metrics.h>
#include <uvpp/core/mock_stream.h>
#include <uvpp/transport/address.h>
#include <uvpp/transport/context.h>
#include <uvpp/transport/manager.h>
#include <uvpp/transport/metrics.h>
#if defined(UVPP_HAS_RPC) && UVPP_HAS_RPC
#include <uvpp/rpc/rpc.h>
#endif

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

#if defined(UVPP_HAS_TRANSPORT_METRICS) && UVPP_HAS_TRANSPORT_METRICS
#if defined(UVPP_HAS_METRICS) && UVPP_HAS_METRICS

namespace {

using uvpp::metrics::Kind;
using uvpp::metrics::MetricSample;
using uvpp::metrics::Registry;
using uvpp::metrics::ReportBatch;
using uvpp::metrics::Reporter;
using uvpp::metrics::ReporterOptions;
using uvpp::transport::ConnectionTag;
using uvpp::transport::ScenarioMetrics;

const MetricSample* FindLabeled(const ReportBatch& batch, const std::string& name,
                                const std::string& labels) {
  for (const auto& sample : batch.samples) {
    if (sample.name == name && sample.labels == labels) return &sample;
  }
  return nullptr;
}

}  // namespace

UVPP_TEST(observability, registry_labeled_metrics_keep_independent_deltas) {
  Registry registry;
  auto* client = registry.AddLabeledCounter("custom.requests", "tag=client", "client requests");
  auto* p2p = registry.AddLabeledCounter("custom.requests", "tag=p2p_peer", "p2p requests");
  CHECK_TRUE(client != nullptr);
  CHECK_TRUE(p2p != nullptr);
  CHECK_TRUE(registry.AddLabeledCounter("custom.requests", "tag=client", "duplicate") == nullptr);
  auto* client_gauge =
      registry.AddLabeledGauge("custom.pending", "tag=client", "pending client requests");
  auto* p2p_gauge = registry.AddLabeledGauge("custom.pending", "tag=p2p_peer", "pending p2p");
  CHECK_TRUE(client_gauge != nullptr);
  CHECK_TRUE(p2p_gauge != nullptr);
  auto* client_hist =
      registry.AddLabeledHistogram("custom.rtt_ms", "tag=client", {1, 5, 10}, "client rtt");
  auto* p2p_hist =
      registry.AddLabeledHistogram("custom.rtt_ms", "tag=p2p_peer", {1, 5, 10}, "p2p rtt");
  CHECK_TRUE(client_hist != nullptr);
  CHECK_TRUE(p2p_hist != nullptr);

  client->Add(3);
  p2p->Add(7);
  client_gauge->Set(2);
  p2p_gauge->Set(5);
  client_hist->Observe(2.0);
  p2p_hist->Observe(8.0);

  ReporterOptions opts;
  opts.delta = true;
  std::vector<ReportBatch> batches;
  opts.callback = [&batches](const ReportBatch& batch) { batches.push_back(batch); };
  auto created = Reporter::Create(&registry, opts);
  CHECK_TRUE(created);
  if (!created) return;
  auto reporter = std::move(*created);
  CHECK_EQ(reporter->ReportNow(), 0);
  CHECK_EQ(batches.size(), std::size_t{1});
  const ReportBatch& first = batches[0];
  const auto* c1 = FindLabeled(first, "custom.requests", "tag=client");
  const auto* p1 = FindLabeled(first, "custom.requests", "tag=p2p_peer");
  CHECK_TRUE(c1 != nullptr && c1->counter_value == 3);
  CHECK_TRUE(p1 != nullptr && p1->counter_value == 7);
  const auto* ch1 = FindLabeled(first, "custom.rtt_ms", "tag=client");
  const auto* ph1 = FindLabeled(first, "custom.rtt_ms", "tag=p2p_peer");
  CHECK_TRUE(ch1 != nullptr && ch1->histogram_count == 1 && ch1->histogram_sum == 2.0);
  CHECK_TRUE(ph1 != nullptr && ph1->histogram_count == 1 && ph1->histogram_sum == 8.0);

  client->Add(4);  // 3 -> 7: delta must be 4, not affected by p2p's 7.
  p2p_hist->Observe(15.0);
  CHECK_EQ(reporter->ReportNow(), 0);
  CHECK_EQ(batches.size(), std::size_t{2});
  const ReportBatch& second = batches[1];
  const auto* c2 = FindLabeled(second, "custom.requests", "tag=client");
  const auto* p2 = FindLabeled(second, "custom.requests", "tag=p2p_peer");
  CHECK_TRUE(c2 != nullptr && c2->counter_value == 4);
  CHECK_TRUE(p2 != nullptr && p2->counter_value == 0);
  const auto* ph2 = FindLabeled(second, "custom.rtt_ms", "tag=p2p_peer");
  CHECK_TRUE(ph2 != nullptr && ph2->histogram_count == 1 && ph2->histogram_sum == 15.0);
  const auto* ch2 = FindLabeled(second, "custom.rtt_ms", "tag=client");
  CHECK_TRUE(ch2 != nullptr && ch2->histogram_count == 0);

  bool saw_label_meta = false;
  for (const auto& meta : registry.metadata()) {
    if (meta.name == "custom.requests" && meta.labels == "tag=p2p_peer") saw_label_meta = true;
  }
  CHECK_TRUE(saw_label_meta);
  reporter.reset();
}

UVPP_TEST(observability, scenario_direct_api_snapshot_rates_pending_and_registry) {
  Registry registry;
  ScenarioMetrics::Options options;
  options.registry = &registry;
  auto created = ScenarioMetrics::Create(options);
  CHECK_TRUE(created);
  if (!created) return;
  auto metrics = *created;
  // The same metric names are already registered for this registry.
  CHECK_TRUE(!ScenarioMetrics::Create(options));

  const auto client = ConnectionTag::kClient;
  const auto p2p = ConnectionTag::kP2pPeer;
  const auto s2s = ConnectionTag::kServerToServer;
  metrics->RecordConnectionAttempt(client, uvpp::transport::Kind::kTcp, 3);
  metrics->RecordConnectionOpened(client, uvpp::transport::Kind::kTcp, 2);
  metrics->RecordConnectionClosed(client, uvpp::transport::Kind::kTcp, 1);
  metrics->RecordConnectionFailed(client, uvpp::transport::Kind::kKcp, true, 1);
  metrics->RecordBytes(client, uvpp::transport::Kind::kTcp, 100, 200);
  metrics->RecordPacketsSent(client, uvpp::transport::Kind::kTcp, 100);
  metrics->RecordPacketsReceived(client, uvpp::transport::Kind::kTcp, 80);
  metrics->RecordRetransmits(client, uvpp::transport::Kind::kTcp, 5);
  metrics->RecordPacketLoss(client, uvpp::transport::Kind::kTcp, 2);
  metrics->RecordRtt(client, uvpp::transport::Kind::kTcp, 10.0);
  metrics->RecordRtt(client, uvpp::transport::Kind::kTcp, 30.0);
  metrics->RecordHolePunchStunRequest(p2p, uvpp::transport::Kind::kP2p, 4);
  metrics->RecordHolePunchSuccess(p2p, uvpp::transport::Kind::kP2p, 12.0);
  metrics->RecordHolePunchFailure(p2p, uvpp::transport::Kind::kP2p, 28.0);
  metrics->RecordHolePunchSuccess(p2p, uvpp::transport::Kind::kP2p, 20.0);
  metrics->RecordHolePunchRelayFallback(p2p, uvpp::transport::Kind::kP2p, 1);
  metrics->RecordConnectionOpened(s2s, uvpp::transport::Kind::kKcp, 1);
  metrics->RecordPacketsSent(s2s, uvpp::transport::Kind::kKcp, 40);
  metrics->RecordRetransmits(s2s, uvpp::transport::Kind::kKcp, 4);
  {
    ScenarioMetrics::PendingScope scope(metrics.get(), client, uvpp::transport::Kind::kTcp);
    ScenarioMetrics::PendingScope scope2(metrics.get(), client, uvpp::transport::Kind::kTcp);
    ScenarioMetrics::PendingScope scope3(metrics.get(), p2p, uvpp::transport::Kind::kP2p);
    CHECK_EQ(metrics->PendingRequests(client), std::int64_t{2});
    CHECK_EQ(metrics->PendingRequests(p2p), std::int64_t{1});
  }
  CHECK_EQ(metrics->PendingRequests(client), std::int64_t{0});
  CHECK_EQ(metrics->PendingRequests(p2p), std::int64_t{0});
  metrics->SetPendingRequests(client, uvpp::transport::Kind::kTcp, 3);
  metrics->AddPendingRequests(client, uvpp::transport::Kind::kTcp, -10);
  CHECK_EQ(metrics->PendingRequests(client), std::int64_t{0});

  const auto cs = metrics->TagSnapshot(client);
  CHECK_EQ(cs.connections_attempted, std::uint64_t{3});
  CHECK_EQ(cs.connections_opened, std::uint64_t{2});
  CHECK_EQ(cs.connections_active, std::int64_t{1});
  CHECK_EQ(cs.connections_closed, std::uint64_t{1});
  CHECK_EQ(cs.connections_failed, std::uint64_t{1});
  CHECK_EQ(cs.connections_timeouts, std::uint64_t{1});
  CHECK_EQ(cs.by_transport[0].tx_bytes, std::uint64_t{200});
  CHECK_EQ(cs.by_transport[0].rx_bytes, std::uint64_t{100});
  CHECK_EQ(cs.by_transport[0].retransmits, std::uint64_t{5});
  CHECK_EQ(cs.rtt_count, std::uint64_t{2});
  CHECK_TRUE(cs.AverageRttMs() > 19.9 && cs.AverageRttMs() < 20.1);
  CHECK_TRUE(cs.RetransmitRate() > 0.049 && cs.RetransmitRate() < 0.051);

  const auto ps = metrics->TagSnapshot(p2p);
  CHECK_EQ(ps.hole_punch_stun_requests, std::uint64_t{4});
  CHECK_EQ(ps.hole_punch_pairs_succeeded, std::uint64_t{2});
  CHECK_EQ(ps.hole_punch_pairs_failed, std::uint64_t{1});
  CHECK_EQ(ps.hole_punch_relay_fallbacks, std::uint64_t{1});
  CHECK_TRUE(ps.HolePunchSuccessRate() > 0.666 && ps.HolePunchSuccessRate() < 0.667);
  CHECK_EQ(ps.hole_punch_check_count, std::uint64_t{3});
  CHECK_TRUE(ps.AverageHolePunchCheckMs() > 19.9 && ps.AverageHolePunchCheckMs() < 20.1);

  const auto ss = metrics->TagSnapshot(s2s);
  CHECK_EQ(ss.connections_active, std::int64_t{1});
  CHECK_TRUE(ss.RetransmitRate() > 0.099 && ss.RetransmitRate() < 0.101);

  ReporterOptions ro;
  ro.delta = false;
  ReportBatch batch;
  ro.callback = [&batch](const ReportBatch& b) { batch = b; };
  auto rep = Reporter::Create(&registry, ro);
  CHECK_TRUE(rep);
  if (!rep) return;
  auto reporter2 = std::move(*rep);
  CHECK_EQ(reporter2->ReportNow(), 0);
  const auto* client_attempts =
      FindLabeled(batch, "uvpp.transport.connections.attempts", "tag=client");
  CHECK_TRUE(client_attempts != nullptr && client_attempts->counter_value == 3);
  const auto* p2p_success =
      FindLabeled(batch, "uvpp.hole_punch.pairs_succeeded", "tag=p2p_peer");
  CHECK_TRUE(p2p_success != nullptr && p2p_success->counter_value == 2);
  const auto* p2p_rate =
      FindLabeled(batch, "uvpp.hole_punch.success_rate_permille", "tag=p2p_peer");
  CHECK_TRUE(p2p_rate != nullptr && p2p_rate->gauge_value == 667);
  const auto* client_retrans_rate =
      FindLabeled(batch, "uvpp.transport.retransmit_rate_permille", "tag=client");
  CHECK_TRUE(client_retrans_rate != nullptr && client_retrans_rate->gauge_value == 50);
  const auto* client_rtt = FindLabeled(batch, "uvpp.transport.rtt_ms", "tag=client");
  CHECK_TRUE(client_rtt != nullptr && client_rtt->histogram_count == 2);
  reporter2.reset();

  metrics->Reset();
  const auto cleared = metrics->Snapshot();
  CHECK_EQ(cleared.Tag(client).connections_opened, std::uint64_t{0});
  CHECK_EQ(cleared.Tag(p2p).hole_punch_pairs_succeeded, std::uint64_t{0});
  CHECK_EQ(cleared.Tag(s2s).connections_active, std::int64_t{0});
}

UVPP_TEST(observability, scenario_consumes_router_manager_and_ice_sink_events) {
  auto metrics = *ScenarioMetrics::Create();
  uvpp::metrics::MetricSink* sink = metrics.get();

  uvpp::metrics::EmitCounter(sink, "transport.dial.attempts", 2.0, "kind=tcp,tag=client", "count");
  uvpp::metrics::EmitCounter(sink, "transport.dial.success", 1.0, "kind=tcp,tag=client", "count");
  uvpp::metrics::EmitCounter(sink, "transport.dial.failures", 1.0, "kind=kcp,tag=client", "count");
  uvpp::metrics::EmitCounter(sink, "transport.dial.timeouts", 1.0, "kind=quic,tag=client", "count");
  uvpp::metrics::EmitEvent(sink, "transport.connection.opened", "tag=client,transport=tcp,priority=normal", "opened");
  uvpp::metrics::EmitCounter(sink, "transport.connection.opened", 1.0, "tag=client,transport=tcp,priority=normal", "count");
  uvpp::metrics::EmitGauge(sink, "transport.connections.active", 1.0, "tag=client,transport=tcp,priority=normal", "connections");
  uvpp::metrics::EmitCounter(sink, "transport.bytes_written", 256.0, "kind=tcp,tag=client", "bytes");
  uvpp::metrics::EmitCounter(sink, "transport.bytes_read", 128.0, "kind=tcp,tag=client", "bytes");
  uvpp::metrics::EmitCounter(sink, "transport.packets_sent", 10.0, "kind=tcp,tag=client", "count");
  uvpp::metrics::EmitCounter(sink, "transport.retransmits", 1.0, "kind=tcp,tag=client", "count");
  uvpp::metrics::EmitHistogram(sink, "transport.rtt_ms", 24.0, "kind=tcp,tag=client", "ms");
  uvpp::metrics::EmitEvent(sink, "transport.closed", "kind=tcp,tag=client", "router stream closed");

  const char* ice_labels = "tag=p2p_peer,transport=p2p";
  uvpp::metrics::EmitCounter(sink, "holepunch.stun.requests", 2.0, ice_labels, "count");
  uvpp::metrics::EmitCounter(sink, "holepunch.pairs.succeeded", 1.0, ice_labels, "count");
  uvpp::metrics::EmitCounter(sink, "holepunch.pairs.failed", 1.0, ice_labels, "count");
  uvpp::metrics::EmitHistogram(sink, "holepunch.check_ms", 15.0, ice_labels, "ms");
  uvpp::metrics::EmitCounter(sink, "holepunch.relay.fallbacks", 1.0, ice_labels, "count");

  uvpp::metrics::EmitEvent(sink, "transport.connection.closed", "tag=client,transport=tcp", "closed");
  uvpp::metrics::EmitCounter(sink, "transport.connection.closed", 1.0, "tag=client,transport=tcp", "count");
  uvpp::metrics::EmitGauge(sink, "transport.connections.active", -1.0, "tag=client,transport=tcp", "connections");
  // 再关一次不能把 active 减成负数。
  uvpp::metrics::EmitGauge(sink, "transport.connections.active", -1.0, "tag=client,transport=tcp", "connections");
  uvpp::metrics::EmitEvent(sink, "transport.timeout", "kind=kcp,tag=server_to_server", "timeout");
  uvpp::metrics::EmitCounter(sink, "unknown.metric", 1.0, "tag=client", "count");
  uvpp::metrics::EmitEvent(sink, "unknown.event", "tag=client", "ignored");

  const auto client = metrics->TagSnapshot(ConnectionTag::kClient);
  CHECK_EQ(client.connections_attempted, std::uint64_t{2});
  CHECK_EQ(client.dial_successes, std::uint64_t{1});
  CHECK_EQ(client.dial_failures, std::uint64_t{1});
  CHECK_EQ(client.connections_failed, std::uint64_t{2});  // dial failure + timeout
  CHECK_EQ(client.connections_timeouts, std::uint64_t{1});
  CHECK_EQ(client.connections_opened, std::uint64_t{1});
  CHECK_EQ(client.connections_closed, std::uint64_t{1});
  CHECK_EQ(client.connections_active, std::int64_t{0});
  CHECK_EQ(client.tx_bytes, std::uint64_t{256});
  CHECK_EQ(client.rx_bytes, std::uint64_t{128});
  CHECK_EQ(client.rx_packets, std::uint64_t{0});
  CHECK_EQ(client.tx_packets, std::uint64_t{10});
  CHECK_EQ(client.retransmits, std::uint64_t{1});
  CHECK_TRUE(client.RetransmitRate() > 0.099 && client.RetransmitRate() < 0.101);
  CHECK_EQ(client.rtt_count, std::uint64_t{1});
  CHECK_TRUE(client.AverageRttMs() > 23.9 && client.AverageRttMs() < 24.1);
  CHECK_EQ(client.streams_closed, std::uint64_t{1});

  const auto p2p = metrics->TagSnapshot(ConnectionTag::kP2pPeer);
  CHECK_EQ(p2p.by_transport[6].hole_punch_stun_requests, std::uint64_t{2});
  CHECK_EQ(p2p.hole_punch_pairs_succeeded, std::uint64_t{1});
  CHECK_EQ(p2p.hole_punch_pairs_failed, std::uint64_t{1});
  CHECK_EQ(p2p.hole_punch_relay_fallbacks, std::uint64_t{1});
  CHECK_EQ(p2p.hole_punch_check_count, std::uint64_t{1});
  CHECK_TRUE(p2p.HolePunchSuccessRate() > 0.499 && p2p.HolePunchSuccessRate() < 0.501);

  const auto s2s = metrics->TagSnapshot(ConnectionTag::kServerToServer);
  CHECK_EQ(s2s.connections_timeouts, std::uint64_t{1});
  CHECK_EQ(s2s.connections_failed, std::uint64_t{1});
  const auto stats = metrics->stats();
  CHECK_EQ(stats.unmapped, std::uint64_t{2});
  CHECK_TRUE(stats.mapped >= 20);
}

UVPP_TEST(observability, scenario_wired_to_connection_manager_and_mock_stream) {
  uvpp::LoopThread thread("uvpp.observability.manager");
  CHECK_EQ(thread.Start(), 0);
  auto metrics = *ScenarioMetrics::Create();
  std::shared_ptr<uvpp::transport::ConnectionManager> manager;
  thread.RunInLoopSync([&]() {
    uvpp::transport::ManagerOptions options;
    options.sink = metrics;
    options.sweep_interval = 10s;
    auto created = uvpp::transport::ConnectionManager::Create(thread.loop(), options);
    if (created) manager = *created;
  });
  CHECK_TRUE(manager != nullptr);

  uvpp::transport::ConnectionHandle handle;
  std::shared_ptr<uvpp::MockStream> raw;
  thread.RunInLoopSync([&]() {
    raw = uvpp::MockStream::Create(thread.loop());
    uvpp::transport::ConnectionContext context;
    context.tag = ConnectionTag::kClient;
    context.transport = uvpp::transport::Kind::kTcp;
    auto adopted = manager->Adopt(raw, context);
    if (adopted) handle = *adopted;
  });
  CHECK_TRUE(handle.id != 0);
  const auto opened = metrics->TagSnapshot(ConnectionTag::kClient);
  CHECK_EQ(opened.connections_opened, std::uint64_t{1});
  CHECK_EQ(opened.connections_active, std::int64_t{1});
  CHECK_EQ(opened.by_transport[0].connections_opened, std::uint64_t{1});

  thread.RunInLoopSync([&]() { manager->Close(handle.id, 0); });
  const auto closed = metrics->TagSnapshot(ConnectionTag::kClient);
  CHECK_EQ(closed.connections_closed, std::uint64_t{1});
  CHECK_EQ(closed.connections_active, std::int64_t{0});

  thread.RunInLoopSync([&]() { manager.reset(); });
  thread.Stop();
  thread.Join();
}


#if defined(UVPP_HAS_RPC) && UVPP_HAS_RPC
namespace {

uvpp::Task<uvpp::Result<std::string>> SlowRpcHandler(std::string_view /*method*/,
                                               std::string_view /*payload*/,
                                               uvpp::CancelToken token) {
  auto slept = co_await uvpp::SleepFor(60ms, token);
  if (!slept) co_return uvpp::Error(slept.error() != 0 ? slept.error() : UV_ECANCELED);
  co_return std::string("done");
}

struct RpcPendingOutcome {
  std::atomic<int> done{0};
  int status = -1;
  std::int64_t client_inflight = -1;
  std::int64_t server_inflight = -1;
};

uvpp::Task<void> ProbeRpcPending(std::shared_ptr<uvpp::rpc::Client> client,
                           RpcPendingOutcome* out) {
  auto called = co_await client->Call("slow", "");
  out->status = called ? 0 : called.error();
  out->done.store(1, std::memory_order_release);
}

uvpp::Task<void> ObserveRpcPending(std::shared_ptr<ScenarioMetrics> client_metrics,
                             std::shared_ptr<ScenarioMetrics> server_metrics,
                             RpcPendingOutcome* out) {
  co_await uvpp::SleepFor(15ms);
  out->client_inflight = client_metrics->PendingRequests(ConnectionTag::kClient);
  out->server_inflight = server_metrics->PendingRequests(ConnectionTag::kClient);
  while (out->done.load(std::memory_order_acquire) == 0) {
    co_await uvpp::SleepFor(2ms);
  }
}

uvpp::Task<void> RunRpcServer(std::shared_ptr<uvpp::rpc::Server> server,
                               std::atomic<int>* done) {
  (void)co_await server->Run();
  done->store(1, std::memory_order_release);
}

}  // namespace

UVPP_TEST(observability, rpc_pending_requests_are_tracked_and_released) {
  uvpp::LoopThread thread("uvpp.observability.rpc");
  CHECK_EQ(thread.Start(), 0);
  auto client_metrics = *ScenarioMetrics::Create();
  auto server_metrics = *ScenarioMetrics::Create();
  std::shared_ptr<uvpp::rpc::Server> server;
  std::shared_ptr<uvpp::rpc::Client> client;
  RpcPendingOutcome outcome;
  std::atomic<int> run_done{0};

  thread.RunInLoopSync([&]() {
    auto wire = uvpp::MockStream::CreatePair(thread.loop());
    uvpp::rpc::Options so;
    so.metrics = server_metrics;
    so.tag = ConnectionTag::kClient;
    so.transport = uvpp::transport::Kind::kTcp;
    auto created_server = uvpp::rpc::Server::Create(wire.server, so);
    if (created_server) {
      server = *created_server;
      (void)server->On("slow", SlowRpcHandler);
    }
    uvpp::rpc::Options co;
    co.metrics = client_metrics;
    co.tag = ConnectionTag::kClient;
    co.transport = uvpp::transport::Kind::kTcp;
    auto created_client = uvpp::rpc::Client::Create(wire.client, co);
    if (created_client) client = *created_client;
  });
  CHECK_TRUE(server != nullptr && client != nullptr);
  if (!server || !client) {
    thread.Stop();
    thread.Join();
    return;
  }
  UVPP_GO(thread.loop(), RunRpcServer(server, &run_done));
  UVPP_GO(thread.loop(), ProbeRpcPending(client, &outcome));
  UVPP_GO(thread.loop(), ObserveRpcPending(client_metrics, server_metrics, &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.load() == 1; }, 5s));
  CHECK_EQ(outcome.status, 0);
  CHECK_EQ(outcome.client_inflight, std::int64_t{1});
  CHECK_EQ(outcome.server_inflight, std::int64_t{1});
  CHECK_EQ(client_metrics->PendingRequests(ConnectionTag::kClient), std::int64_t{0});
  CHECK_EQ(server_metrics->PendingRequests(ConnectionTag::kClient), std::int64_t{0});

  thread.RunInLoopSync([&]() {
    client->Close();
    server->Close();
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return client_metrics->PendingRequests(ConnectionTag::kClient) == 0; }, 2s));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return run_done.load() == 1; }, 2s));
  thread.RunInLoopSync([&]() {
    client.reset();
    server.reset();
  });
  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_RPC

#endif  // UVPP_HAS_METRICS
#endif  // UVPP_HAS_TRANSPORT_METRICS
