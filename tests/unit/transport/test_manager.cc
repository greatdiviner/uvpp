// v3.67: multi-role Node + unified ConnectionManager.
//
// SPDX-License-Identifier: MIT

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <uvpp/core/mock_stream.h>
#include <uvpp/uvpp.h>
#include <uvpp/transport/tcp_stream.h>

#include "test_framework.h"
#include "test_support.h"

#if defined(UVPP_HAS_TRANSPORT_MANAGER) && UVPP_HAS_TRANSPORT_MANAGER

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::Task;
using uvpp::transport::Address;
using uvpp::transport::ConnectionContext;
using uvpp::transport::ConnectionHandle;
using uvpp::transport::ConnectionManager;
using uvpp::transport::ConnectionRole;
using uvpp::transport::ConnectionTag;
using uvpp::transport::Kind;
using uvpp::transport::ManagerOptions;
using uvpp::transport::Node;
using uvpp::transport::NodeOptions;
using uvpp::transport::ReconnectPolicy;
using uvpp::transport::TrafficPriority;

struct PingOutcome {
  std::atomic<int> done{0};
  int status = 0;
  std::string reply;
  std::shared_ptr<uvpp::Stream> stream;
  uvpp::transport::DialResult dial;
};

Task<void> NodeDialPing(std::shared_ptr<Node> node, Endpoint target, PingOutcome* out) {
  auto dialed = co_await node->Dial(target);
  if (!dialed) {
    out->status = dialed.error();
    out->done.store(1, std::memory_order_release);
    co_return;
  }
  out->dial = *dialed;
  out->stream = dialed->stream;
  auto written = co_await dialed->stream->Write("ping\n");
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
  out->status = 0;
  out->done.store(1, std::memory_order_release);
}

Task<void> NodeDialStatus(std::shared_ptr<Node> node, Endpoint target, std::atomic<int>* done,
                          int* status) {
  auto dialed = co_await node->Dial(target);
  *status = dialed ? 0 : dialed.error();
  if (dialed) dialed->stream->Close();
  done->store(1, std::memory_order_release);
}

Task<void> NodeDialRetryStatus(std::shared_ptr<Node> node, Endpoint target, std::uint32_t attempts,
                                std::atomic<int>* done, int* status) {
  auto dialed = co_await node->DialWithRetry(target, attempts);
  *status = dialed ? 0 : dialed.error();
  done->store(1, std::memory_order_release);
}

Task<void> ShutdownNode(std::shared_ptr<Node> node, std::atomic<int>* done, int* status) {
  auto stopped = co_await node->Shutdown(1s);
  *status = stopped ? 0 : stopped.error();
  done->store(1, std::memory_order_release);
}

}  // namespace

UVPP_TEST(transport_manager, reconnect_policy_backoff_and_bounds) {
  ReconnectPolicy policy;
  policy.initial_delay = 10ms;
  policy.max_delay = 50ms;
  policy.multiplier = 2.0;
  policy.jitter = 0.0;
  CHECK_TRUE(policy.Valid());
  CHECK_EQ(policy.Delay(0).count(), 10);
  CHECK_EQ(policy.Delay(1).count(), 20);
  CHECK_EQ(policy.Delay(2).count(), 40);
  CHECK_EQ(policy.Delay(3).count(), 50);
  CHECK_EQ(policy.Delay(30).count(), 50);

  // Jitter stays inside [base*(1-j), base*(1+j)] and deterministic for seed.
  policy.jitter = 0.5;
  const auto low = policy.Delay(0, 0.0);
  const auto high = policy.Delay(0, 0.999999);
  CHECK_TRUE(low.count() >= 5 && low.count() <= 10);
  CHECK_TRUE(high.count() >= 10 && high.count() <= 15);
  CHECK_EQ(policy.Delay(2).count(), policy.Delay(2).count());

  ReconnectPolicy invalid;
  invalid.max_delay = 1ms;
  invalid.initial_delay = 10ms;
  CHECK_TRUE(!invalid.Valid());
}

UVPP_TEST(transport_manager, adopt_activity_idle_eviction_and_cancel_root) {
  LoopThread thread("uvpp.manager.adopt");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<ConnectionManager> manager;
  thread.RunInLoopSync([&]() {
    ManagerOptions options;
    options.max_connections = 1;
    options.idle_timeout = 50ms;
    options.sweep_interval = 10s;  // deterministic: tests call Sweep explicitly
    auto created = ConnectionManager::Create(thread.loop(), options);
    if (created) manager = *created;
  });
  CHECK_TRUE(manager != nullptr);

  std::shared_ptr<MockStream> raw;
  ConnectionHandle handle;
  thread.RunInLoopSync([&]() {
    raw = MockStream::Create(thread.loop());
    ConnectionContext context;
    context.tag = ConnectionTag::kServerToServer;
    context.priority = TrafficPriority::kHigh;
    context.transport = Kind::kKcp;
    context.tenant = "tenant-a";
    auto adopted = manager->Adopt(raw, context);
    if (adopted) handle = *adopted;
  });
  CHECK_TRUE(handle.id != 0);
  CHECK_TRUE(handle.stream != nullptr);
  CHECK_TRUE(handle.stream.get() != raw.get());
  CHECK_EQ(handle.context.connection_id, handle.id);
  CHECK_EQ(static_cast<int>(handle.context.tag),
           static_cast<int>(ConnectionTag::kServerToServer));
  CHECK_TRUE(handle.token.valid());
  CHECK_EQ(manager->Count(), 1u);
  CHECK_EQ(manager->Count(ConnectionTag::kServerToServer), 1u);
  CHECK_EQ(manager->Stats().opened, 1u);

  // Admission cap is enforced.
  uvpp::Result<ConnectionHandle> rejected = uvpp::Error(0);
  thread.RunInLoopSync([&]() {
    auto extra = MockStream::Create(thread.loop());
    ConnectionContext context;
    context.tag = ConnectionTag::kClient;
    rejected = manager->Adopt(extra, context);
  });
  CHECK_TRUE(!rejected);
  CHECK_EQ(rejected.error(), UV_EMFILE);
  CHECK_EQ(manager->Stats().rejected, 1u);

  // Managed wrapper records read/write activity and forwards bytes.
  raw->Feed("hello\n");
  std::atomic<int> done{0};
  auto read_task = [](std::shared_ptr<uvpp::Stream> stream, std::atomic<int>* done,
                      std::string* out) -> Task<void> {
    auto line = co_await stream->ReadUntil("\n", 64);
    if (line) *out = *line;
    auto written = co_await stream->Write("ok\n");
    if (!written) *out += "!";
    done->store(1, std::memory_order_release);
  };
  std::string received;
  UVPP_GO(thread.loop(), read_task(handle.stream, &done, &received));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.load() == 1; }, 5s));
  CHECK_EQ(received, std::string("hello\n"));
  CHECK_TRUE(manager->Stats().bytes_read >= 6u);
  CHECK_TRUE(manager->Stats().bytes_written >= 3u);

  // Idle timeout evicts and cancels the child token.
  std::size_t swept = 0;
  thread.RunInLoopSync([&]() {
    swept = manager->Sweep(uvpp::MonotonicNanos() + 1'000'000'000ull);
  });
  CHECK_EQ(swept, 1u);
  CHECK_EQ(manager->Count(), 0u);
  CHECK_TRUE(!raw->IsOpen());
  CHECK_TRUE(handle.token.cancelled());
  CHECK_EQ(manager->Stats().evicted, 1u);
  CHECK_EQ(manager->Stats().active, 0u);

  // Shutdown cancels root; Adopt afterwards fails with UV_ECANCELED.
  thread.RunInLoopSync([&]() { manager->Shutdown(); });
  CHECK_TRUE(manager->shutdown());
  CHECK_TRUE(manager->token().cancelled());
  uvpp::Result<ConnectionHandle> after_shutdown = uvpp::Error(0);
  thread.RunInLoopSync([&]() {
    auto extra = MockStream::Create(thread.loop());
    ConnectionContext context;
    after_shutdown = manager->Adopt(extra, context);
  });
  CHECK_TRUE(!after_shutdown);
  CHECK_EQ(after_shutdown.error(), UV_ECANCELED);

  thread.RunInLoopSync([&]() { manager.reset(); });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(transport_manager, breaker_gates_and_recovers_after_cooldown) {
  LoopThread thread("uvpp.manager.breaker");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<ConnectionManager> manager;
  thread.RunInLoopSync([&]() {
    ManagerOptions options;
    options.sweep_interval = 10s;
    options.circuit.window = 1;
    options.circuit.min_samples = 1;
    options.circuit.failure_ratio = 1.0;
    options.circuit.timeout_ratio = 1.0;
    options.circuit.consecutive_failures = 1;
    options.circuit.open_nanos = 60'000'000ull;  // 60 ms
    auto created = ConnectionManager::Create(thread.loop(), options);
    if (created) manager = *created;
  });
  CHECK_TRUE(manager != nullptr);

  uvpp::Result<void> first = uvpp::Error(0);
  uvpp::Result<void> during_open = uvpp::Error(0);
  uvpp::Result<void> after_cooldown = uvpp::Error(0);
  uvpp::Result<void> after_recovery = uvpp::Error(0);
  thread.RunInLoopSync([&]() {
    first = manager->AcquirePeer("203.0.113.9:9000", "tcp");
    manager->RecordPeer("203.0.113.9:9000", "tcp", uvpp::circuit::Outcome::kFailure);
    during_open = manager->AcquirePeer("203.0.113.9:9000", "tcp");
  });
  CHECK_TRUE(static_cast<bool>(first));
  CHECK_TRUE(!during_open);
  CHECK_EQ(during_open.error(), UV_EAGAIN);

  std::this_thread::sleep_for(80ms);  // explicit cooldown wait
  thread.RunInLoopSync([&]() {
    after_cooldown = manager->AcquirePeer("203.0.113.9:9000", "tcp");
    manager->RecordPeer("203.0.113.9:9000", "tcp", uvpp::circuit::Outcome::kSuccess);
    after_recovery = manager->AcquirePeer("203.0.113.9:9000", "tcp");
  });
  CHECK_TRUE(static_cast<bool>(after_cooldown));
  CHECK_TRUE(static_cast<bool>(after_recovery));

  thread.RunInLoopSync([&]() {
    manager->Shutdown();
    manager.reset();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(transport_manager, node_listens_dials_and_adopts_p2p_then_shuts_down) {
  LoopThread thread("uvpp.node.roles");
  CHECK_EQ(thread.Start(), 0);
  std::shared_ptr<Node> node;
  thread.RunInLoopSync([&]() {
    NodeOptions options;
    options.router.connect_timeout = 2s;
    options.router.tag = ConnectionTag::kClient;
    options.router.priority = TrafficPriority::kHigh;
    options.router.tenant = "tenant-a";
    options.accept_tag = ConnectionTag::kClient;
    options.manager.sweep_interval = 10s;
    auto created = Node::Create(thread.loop(), options);
    if (created) node = *created;
  });
  CHECK_TRUE(node != nullptr);

  std::shared_ptr<uvpp::StreamServer> server;
  Endpoint endpoint;
  std::atomic<int> accepted{0};
  thread.RunInLoopSync([&]() {
    auto listened = node->Listen(
        Endpoint::LoopbackIpv4(0),
        [&accepted](std::shared_ptr<uvpp::Stream> stream) -> Task<void> {
          accepted.fetch_add(1, std::memory_order_release);
          for (;;) {
            auto line = co_await stream->ReadUntil("\n", 4096);
            if (!line) co_return;
            auto written = co_await stream->Write(*line);
            if (!written) co_return;
          }
        });
    if (listened) {
      server = *listened;
      endpoint = server->local_endpoint();
    }
  });
  CHECK_TRUE(server != nullptr);
  CHECK_TRUE(endpoint.valid());

  PingOutcome outcome;
  UVPP_GO(thread.loop(), NodeDialPing(node, endpoint, &outcome));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return outcome.done.load() == 1; }, 10s));
  CHECK_EQ(outcome.status, 0);
  CHECK_EQ(outcome.reply, std::string("ping\n"));
  CHECK_EQ(static_cast<int>(outcome.dial.context.role),
           static_cast<int>(ConnectionRole::kDialed));
  CHECK_EQ(static_cast<int>(outcome.dial.context.tag), static_cast<int>(ConnectionTag::kClient));
  CHECK_EQ(static_cast<int>(outcome.dial.context.priority),
           static_cast<int>(TrafficPriority::kHigh));
  CHECK_TRUE(outcome.dial.context.connection_id != 0);
  CHECK_EQ(outcome.dial.stream, node->connections()->Find(outcome.dial.context.connection_id).value());
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return accepted.load() == 1; }, 5s));
  CHECK_TRUE(node->connections()->Count(ConnectionTag::kClient) >= 2u);

  // P2P candidate adoption: same manager, different role/tag/transport.
  ConnectionHandle p2p;
  std::shared_ptr<MockStream> mock_raw;
  thread.RunInLoopSync([&]() {
    mock_raw = MockStream::Create(thread.loop());
    Address candidate = Address::FromRelay(Endpoint::FromString("203.0.113.5:4000"),
                                           "turn.example:3478");
    auto adopted = node->AcceptP2pCandidate(mock_raw, candidate, TrafficPriority::kLow, "tenant-p");
    if (adopted) p2p = *adopted;
  });
  CHECK_TRUE(p2p.id != 0);
  CHECK_EQ(static_cast<int>(p2p.context.role), static_cast<int>(ConnectionRole::kP2p));
  CHECK_EQ(static_cast<int>(p2p.context.tag), static_cast<int>(ConnectionTag::kP2pPeer));
  CHECK_EQ(static_cast<int>(p2p.context.transport), static_cast<int>(Kind::kP2p));
  CHECK_TRUE(p2p.context.remote.IsRelay());
  CHECK_EQ(node->connections()->Count(ConnectionTag::kP2pPeer), 1u);

  // Shutdown is graceful for listeners and cancels/close all managed streams.
  std::atomic<int> shutdown_done{0};
  int shutdown_status = -1;
  UVPP_GO(thread.loop(), ShutdownNode(node, &shutdown_done, &shutdown_status));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return shutdown_done.load() == 1; }, 10s));
  CHECK_EQ(shutdown_status, 0);
  CHECK_EQ(node->connections()->Count(), 0u);
  CHECK_TRUE(!mock_raw->IsOpen());
  CHECK_TRUE(p2p.token.cancelled());
  CHECK_TRUE(!outcome.dial.stream->IsOpen());

  thread.RunInLoopSync([&]() {
    node->Close();
    node.reset();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(transport_manager, node_dial_closed_port_opens_breaker) {
  LoopThread thread("uvpp.node.breaker");
  CHECK_EQ(thread.Start(), 0);
  unsigned short closed_port = 0;
  thread.RunInLoopSync([&]() {
    auto listener = uvpp::TcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0));
    if (listener) {
      closed_port = (*listener)->local_endpoint().port();
      (*listener)->Close();
    }
  });
  CHECK_TRUE(closed_port != 0);

  std::shared_ptr<Node> node;
  thread.RunInLoopSync([&]() {
    NodeOptions options;
    options.router.connect_timeout = 500ms;
    options.router.order = {Kind::kTcp};
    options.router.attempts_per_route = 1;
    options.router.retry_delay = 1ms;
    options.manager.circuit.consecutive_failures = 1;
    options.manager.circuit.min_samples = 1;
    options.manager.circuit.window = 1;
    options.manager.circuit.failure_ratio = 1.0;
    options.manager.circuit.timeout_ratio = 1.0;
    options.manager.circuit.open_nanos = 5'000'000'000ull;
    options.manager.sweep_interval = 10s;
    auto created = Node::Create(thread.loop(), options);
    if (created) node = *created;
  });
  CHECK_TRUE(node != nullptr);

  std::atomic<int> done1{0};
  std::atomic<int> done2{0};
  int status1 = 0;
  int status2 = 0;
  Endpoint target = Endpoint::LoopbackIpv4(closed_port);
  UVPP_GO(thread.loop(), NodeDialStatus(node, target, &done1, &status1));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done1.load() == 1; }, 5s));
  CHECK_TRUE(status1 != 0);
  UVPP_GO(thread.loop(), NodeDialStatus(node, target, &done2, &status2));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done2.load() == 1; }, 5s));
  CHECK_EQ(status2, UV_EAGAIN);

  thread.RunInLoopSync([&]() {
    node->Close();
    node.reset();
  });
  thread.Stop();
  thread.Join();
}

UVPP_TEST(transport_manager, node_dial_with_retry_uses_backoff) {
  LoopThread thread("uvpp.node.retry");
  CHECK_EQ(thread.Start(), 0);
  unsigned short closed_port = 0;
  thread.RunInLoopSync([&]() {
    auto listener = uvpp::TcpListener::Listen(thread.loop(), Endpoint::LoopbackIpv4(0));
    if (listener) {
      closed_port = (*listener)->local_endpoint().port();
      (*listener)->Close();
    }
  });
  CHECK_TRUE(closed_port != 0);

  std::shared_ptr<Node> node;
  thread.RunInLoopSync([&]() {
    NodeOptions options;
    options.router.connect_timeout = 500ms;
    options.router.order = {Kind::kTcp};
    options.router.attempts_per_route = 1;
    options.router.retry_delay = 1ms;
    options.manager.enable_circuit_breaker = false;
    options.manager.reconnect.initial_delay = 15ms;
    options.manager.reconnect.max_delay = 30ms;
    options.manager.reconnect.multiplier = 2.0;
    options.manager.reconnect.jitter = 0.0;
    options.manager.sweep_interval = 10s;
    auto created = Node::Create(thread.loop(), options);
    if (created) node = *created;
  });
  CHECK_TRUE(node != nullptr);

  std::atomic<int> done{0};
  int status = 0;
  const auto started = std::chrono::steady_clock::now();
  UVPP_GO(thread.loop(), NodeDialRetryStatus(node, Endpoint::LoopbackIpv4(closed_port), 2, &done,
                                             &status));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return done.load() == 1; }, 5s));
  const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started);
  CHECK_TRUE(status != 0);
  CHECK_TRUE(elapsed.count() >= 10);
  CHECK_TRUE(node->router()->stats().attempts >= 2u);

  thread.RunInLoopSync([&]() {
    node->Close();
    node.reset();
  });
  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_TRANSPORT_MANAGER
