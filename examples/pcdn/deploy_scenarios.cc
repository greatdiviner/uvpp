// v3.74: one process, three unified-transport scenarios, one tagged metrics view.
//
// The same `Node`/`ConnectionManager` stack carries:
//   1. client  -> server        (tag=client)
//   2. P2P peer connection      (tag=p2p_peer, transport=p2p)
//   3. server  -> server        (tag=server_to_server)
//
// `transport::ScenarioMetrics` is plugged in as the shared MetricSink and prints
// per-tag connections, RTT, retransmit rate, hole-punch success rate and pending
// requests after the exchanges complete.
//
// SPDX-License-Identifier: MIT

#include <cstdio>
#include <memory>
#include <string>

#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/core/loop.h>
#include <uvpp/observability/metrics.h>
#include <uvpp/p2p/p2p_metrics.h>
#include <uvpp/p2p/p2p_scenario_metrics.h>
#include <uvpp/core/mock_stream.h>
#include <uvpp/core/stream.h>
#include <uvpp/transport/stream_server.h>
#include <uvpp/transport/address.h>
#include <uvpp/transport/context.h>
#include <uvpp/transport/kind.h>
#include <uvpp/transport/manager.h>
#include <uvpp/transport/metrics.h>

namespace {

using namespace std::chrono_literals;

using uvpp::Endpoint;
using uvpp::Loop;
using uvpp::MockStream;
using uvpp::Stream;
using uvpp::Task;
using uvpp::transport::Address;
using uvpp::transport::ConnectionContext;
using uvpp::transport::ConnectionHandle;
using uvpp::transport::ConnectionRole;
using uvpp::transport::ConnectionTag;
using uvpp::transport::Kind;
using uvpp::transport::Node;
using uvpp::transport::NodeOptions;
using uvpp::transport::ScenarioMetrics;
using uvpp::transport::TrafficPriority;

Task<void> EchoHandler(std::shared_ptr<Stream> stream) {
  auto line = co_await stream->ReadUntil("\n");
  if (!line) co_return;
  (void)co_await stream->Write(*line);
  stream->Close();
}

Task<int> LineExchange(std::shared_ptr<Stream> stream, std::string request) {
  auto wrote = co_await stream->Write(request);
  if (!wrote) co_return wrote.error();
  auto line = co_await stream->ReadUntil("\n");
  if (!line) co_return line.error();
  if (*line != request) co_return UV_EPROTO;
  co_return 0;
}

std::shared_ptr<Node> MakeNode(Loop* loop, const std::shared_ptr<ScenarioMetrics>& metrics,
                               ConnectionTag tag) {
  NodeOptions options;
  options.router.sink = metrics;
  options.manager.sink = metrics;
  options.router.tag = tag;
  options.router.connect_timeout = 2s;
  options.accept_tag = tag;
  auto created = Node::Create(loop, std::move(options));
  return created ? *created : nullptr;
}

Task<int> RunScenarios(Loop* loop, const std::shared_ptr<ScenarioMetrics>& metrics) {
  auto server_node = MakeNode(loop, metrics, ConnectionTag::kClient);
  if (!server_node) co_return UV_ENOMEM;
  auto listened = server_node->Listen(Endpoint::LoopbackIpv4(0), EchoHandler, {});
  if (!listened) co_return listened.error();
  std::shared_ptr<uvpp::StreamServer> listener = *listened;
  const Endpoint target = listener->local_endpoint();

  // 1) client <-> server over the same Node/ConnectionManager stack.
  auto client_node = MakeNode(loop, metrics, ConnectionTag::kClient);
  if (!client_node) co_return UV_ENOMEM;
  {
    auto dialed = co_await client_node->Dial(target);
    if (!dialed) co_return dialed.error();
    const int rc = co_await LineExchange(dialed->stream, "client\n");
    if (rc != 0) co_return rc;
    dialed->stream->Close();
  }

  // 3) server <-> server on a separate listener tagged server_to_server.
  auto s2s_server_node = MakeNode(loop, metrics, ConnectionTag::kServerToServer);
  if (!s2s_server_node) co_return UV_ENOMEM;
  auto s2s_listened =
      s2s_server_node->Listen(Endpoint::LoopbackIpv4(0), EchoHandler,
                              uvpp::StreamServerOptions{});
  if (!s2s_listened) co_return s2s_listened.error();
  std::shared_ptr<uvpp::StreamServer> s2s_listener = *s2s_listened;
  auto s2s_node = MakeNode(loop, metrics, ConnectionTag::kServerToServer);
  if (!s2s_node) co_return UV_ENOMEM;
  {
    auto dialed = co_await s2s_node->Dial(s2s_listener->local_endpoint());
    if (!dialed) co_return dialed.error();
    const int rc = co_await LineExchange(dialed->stream, "server-to-server\n");
    if (rc != 0) co_return rc;
    dialed->stream->Close();
  }

  // 2) P2P peer connection adopted into the same manager (the wire here is an
  //    in-memory mock; in production this is a P2P Mux/ICE stream).
  auto p2p_node = MakeNode(loop, metrics, ConnectionTag::kP2pPeer);
  if (!p2p_node) co_return UV_ENOMEM;
  auto wire = MockStream::CreatePair(loop);
  ConnectionContext context;
  context.role = ConnectionRole::kP2p;
  context.tag = ConnectionTag::kP2pPeer;
  context.priority = TrafficPriority::kNormal;
  context.transport = Kind::kP2p;
  context.remote = Address::FromEndpoint(Endpoint::LoopbackIpv4(1));
  auto adopted = p2p_node->Adopt(wire.server, context);
  if (!adopted) co_return adopted.error();
  ConnectionHandle peer = *adopted;
  {
    auto wrote = co_await peer.stream->Write("p2p\n");
    if (!wrote) co_return wrote.error();
    auto line = co_await wire.client->ReadUntil("\n");
    if (!line || *line != "p2p\n") co_return UV_EPROTO;
    auto reply = co_await wire.client->Write("pong\n");
    if (!reply) co_return reply.error();
    auto echoed = co_await peer.stream->ReadUntil("\n");
    if (!echoed || *echoed != "pong\n") co_return UV_EPROTO;
    peer.stream->Close();
  }

  // Simulate one hole-punch attempt (in production `ice::AgentOptions::metric_sink`
  // feeds the same calls automatically) and one RTT/retransmit sample per scenario.
  metrics->RecordHolePunchStunRequest(ConnectionTag::kP2pPeer, Kind::kP2p, 2);
  metrics->RecordHolePunchSuccess(ConnectionTag::kP2pPeer, Kind::kP2p, 12.5);
  metrics->RecordHolePunchFailure(ConnectionTag::kP2pPeer, Kind::kP2p, 30.0);
  metrics->RecordRtt(ConnectionTag::kClient, Kind::kTcp, 18.0);
  metrics->RecordPacketsSent(ConnectionTag::kClient, Kind::kTcp, 100);
  metrics->RecordRetransmits(ConnectionTag::kClient, Kind::kTcp, 2);
  metrics->RecordRtt(ConnectionTag::kServerToServer, Kind::kTcp, 9.0);
  {
    ScenarioMetrics::PendingScope pending(metrics.get(), ConnectionTag::kClient, Kind::kTcp);
  }
  metrics->RecordHolePunchRelayFallback(ConnectionTag::kP2pPeer, Kind::kP2p, 1);

#if defined(UVPP_HAS_P2P_NEGOTIATION) && UVPP_HAS_P2P_NEGOTIATION
  // v4.10: typed P2P hole-punch / negotiation / adaptive-switch path, folded
  // through the fixed-cardinality bridge (default tag p2p_peer).
  auto p2p_sink = uvpp::p2p::MakeP2pScenarioMetricsCallback(metrics);
  auto emit = [&](uvpp::ObservedEventType type, bool ok, std::uint32_t value = 0,
                  std::uint32_t target = 0, std::uint64_t us = 0) {
    uvpp::ObservedEvent ev;
    ev.type = type;
    ev.success = ok;
    ev.value = value;
    ev.target = target;
    ev.duration_us = us;
    if (p2p_sink) p2p_sink(ev);
  };
  emit(uvpp::ObservedEventType::kStunResult, true, 0, 0, 4500);
  emit(uvpp::ObservedEventType::kBinderTx, true);
  emit(uvpp::ObservedEventType::kBinderRx, true);
  emit(uvpp::ObservedEventType::kPunchResult, true, 0, 0, 12500);
  emit(uvpp::ObservedEventType::kPathProbeSent, true);
  emit(uvpp::ObservedEventType::kPathProbeReceived, true, 0, 0, 15000);
  emit(uvpp::ObservedEventType::kNegotiationPhase, true, 5);
  emit(uvpp::ObservedEventType::kNegotiationSelectedMode, true, 2, 1);
  emit(uvpp::ObservedEventType::kModeSwitchRequest, true);
  emit(uvpp::ObservedEventType::kModeSwitch, true);
  emit(uvpp::ObservedEventType::kMigrateResult, true);
  emit(uvpp::ObservedEventType::kSocketPortRotated, true, 40123);
  emit(uvpp::ObservedEventType::kUdpDrop, false,
       static_cast<std::uint32_t>(uvpp::UdpDropReason::kRateLimited));
#endif

  listener->Close();
  s2s_listener->Close();
  auto stopped = co_await server_node->Shutdown(1s);
  auto stopped_s2s = co_await s2s_server_node->Shutdown(1s);
  (void)stopped;
  (void)stopped_s2s;
  co_return 0;
}

Task<void> RunAndStop(Loop* loop, std::shared_ptr<ScenarioMetrics> metrics, int* status) {
  *status = co_await RunScenarios(loop, metrics);
  loop->Stop();
}

void PrintTag(const uvpp::transport::ScenarioTagSnapshot& s) {
  std::printf(
      "tag=%-16s active=%lld opened=%llu closed=%llu failed=%llu rtt_avg=%.1fms "
      "retransmit_rate=%.3f hole_punch=%.3f pending=%lld\n",
      uvpp::transport::TagName(s.tag), static_cast<long long>(s.connections_active),
      static_cast<unsigned long long>(s.connections_opened),
      static_cast<unsigned long long>(s.connections_closed),
      static_cast<unsigned long long>(s.connections_failed), s.AverageRttMs(),
      s.RetransmitRate(), s.HolePunchSuccessRate(), static_cast<long long>(s.pending_requests));
  std::printf(
      "  p2p: stun_ok=%llu binder=%llu/%llu punch_ok=%llu probe_rx=%llu selected_mode2=%llu "
      "switch_ok=%llu migrate_ok=%llu port_rotated=%llu udp_drop=%llu\n",
      static_cast<unsigned long long>(s.stun_success),
      static_cast<unsigned long long>(s.binder_tx), static_cast<unsigned long long>(s.binder_rx),
      static_cast<unsigned long long>(s.punch_success),
      static_cast<unsigned long long>(s.path_probe_received),
      static_cast<unsigned long long>(s.negotiate_selected_modes[2]),
      static_cast<unsigned long long>(s.mode_switch_accepted),
      static_cast<unsigned long long>(s.migrate_success),
      static_cast<unsigned long long>(s.socket_port_rotated),
      static_cast<unsigned long long>(
          s.udp_drops[static_cast<std::size_t>(uvpp::UdpDropReason::kRateLimited)]));
}

}  // namespace

int main() {
  auto loop = Loop::Create();
  if (!loop) {
    std::fprintf(stderr, "could not create the event loop\n");
    return 1;
  }
  uvpp::metrics::Registry registry;
  ScenarioMetrics::Options options;
  options.registry = &registry;
  auto created = ScenarioMetrics::Create(options);
  if (!created) {
    std::fprintf(stderr, "metrics create failed: %s\n", uvpp::StrError(created.error()).c_str());
    return 1;
  }
  auto metrics = *created;

  int status = -1;
  UVPP_GO(loop.get(), RunAndStop(loop.get(), metrics, &status));
  loop->Run();
  if (status != 0) {
    std::fprintf(stderr, "scenario run failed: %s\n", uvpp::StrError(status).c_str());
    return 1;
  }

  const auto snapshot = metrics->Snapshot();
  PrintTag(snapshot.Tag(ConnectionTag::kClient));
  PrintTag(snapshot.Tag(ConnectionTag::kP2pPeer));
  PrintTag(snapshot.Tag(ConnectionTag::kServerToServer));
  const auto stats = metrics->stats();
  std::printf("sink mapped=%llu unmapped=%llu\n", static_cast<unsigned long long>(stats.mapped),
              static_cast<unsigned long long>(stats.unmapped));
  return 0;
}
