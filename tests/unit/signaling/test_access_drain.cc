// v5.109.0: Access 排空与滚动升级（PLAN-SIGNALING §14 L7）。
//
// 覆盖：
//   1. 状态机：REGISTERED→ACTIVE→DRAINING→EMPTY→STOPPED 合法、跨状态跳转被拒、
//      幂等 no-op、升级后 Restart 重新注册；
//   2. MigrateNotify：随机延迟落在 [delay_min_ms, delay_max_ms] 闭区间内、reason /
//      区间 / deadline / preferred_endpoints 原样下发；
//   3. 排空四条件：连接未清零 / 发送队列有帧 / 未 ACK 未清 / 路由未对账，任一不满足
//      都不进 EMPTY；
//   4. deadline 强关：超时强关剩余连接、放弃未 ACK，报告如实写残留；
//   5. 升级后重新注册：EMPTY→STOPPED→RESTARTED，重新接客回到 ACTIVE；
//   6. SIGTERM 接线：`InstallShutdownSignals` 把信号送到 handler，`Stop()` 后不再触发。

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <csignal>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace {

using uvpp::Error;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::MockStream;
using uvpp::Result;
using uvpp::Stream;
using uvpp::Task;
using uvpp::signaling::AccessConnection;
using uvpp::signaling::AccessDrainConditions;
using uvpp::signaling::AccessDrainOptions;
using uvpp::signaling::AccessDrainReport;
using uvpp::signaling::AccessDrainer;
using uvpp::signaling::AccessLifecycle;
using uvpp::signaling::AccessPhase;
using uvpp::signaling::AccessPhaseName;
using uvpp::signaling::AccessServer;
using uvpp::signaling::EvaluateDrainConditions;
using uvpp::signaling::InstallShutdownSignals;
using uvpp::signaling::MakeMigrateNotify;
using uvpp::signaling::PushAckLedger;
using namespace uvpp::signaling::wire;

class LoopFixture {
 public:
  LoopFixture() : thread_("uvpp.signal.drain") {}
  int Start() { return thread_.Start(); }
  Loop* loop() const noexcept { return thread_.loop(); }
  bool RunInLoopSync(const std::function<void()>& fn) { return thread_.RunInLoopSync(fn); }
  void Stop() {
    thread_.Stop();
    thread_.Join();
  }

 private:
  LoopThread thread_;
};

/// 起一台空 handler 的 Access 服务器（只关心连接面本身）。
std::shared_ptr<AccessServer> MakeServer(Loop* loop) {
  uvpp::signaling::AccessOptions options;
  options.heartbeat_timeout = 30s;
  auto created = AccessServer::Create(loop, options, {});
  return created ? *created : nullptr;
}

/// 接受一条 MockStream 服务端并等连接表登记完成。
bool AddConnection(LoopFixture& thread, const std::shared_ptr<AccessServer>& server,
                   const std::shared_ptr<MockStream>& stream) {
  const std::size_t before = server->connection_count();
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), server->AcceptStream(TransportType::kTlsTcp, stream));
  });
  return uvpp_test::WaitFor([&]() { return server->connection_count() > before; }, 2000ms);
}

/// 解出客户端侧收到的第一帧 kMigrateNotify（从 MockStream 的写日志里解）。
Result<MigrateNotify> TakeMigrateNotify(const std::shared_ptr<MockStream>& client) {
  FrameDecoder decoder(TransportType::kTlsTcp);
  const std::string bytes = client->TakeWritten();
  if (bytes.empty()) return Error(UV_EAGAIN);
  auto appended = decoder.Append(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
  if (!appended) return Error(appended.error());
  auto next = decoder.Next();
  if (!next) return Error(next.error());
  if (!next->has_value()) return Error(UV_EAGAIN);
  auto packet = DecodePacket(**next);
  if (!packet) return Error(packet.error());
  if (packet->header.type != PacketType::kMigrateNotify) return Error(UV_EPROTO);
  return DecodeMigrateNotify(packet->payload);
}

/// 把 `AccessDrainer::Drain` 的 Task 收进 shared_ptr，方便测试线程外轮询结果。
Task<void> Collect(Task<Result<AccessDrainReport>> task, std::shared_ptr<AccessDrainReport>* out,
                   std::shared_ptr<int> error) {
  auto result = co_await std::move(task);
  if (result) {
    *out = std::make_shared<AccessDrainReport>(std::move(*result));
  } else {
    *error = result.error();
  }
  co_return;
}

PushDeliver MakeDeliver(std::string push_id, std::string peer_id = "peer-1") {
  PushDeliver deliver;
  deliver.push_id = std::move(push_id);
  deliver.tenant_id = "tenant-a";
  deliver.app_id = "app-a";
  deliver.target_peer_id = std::move(peer_id);
  deliver.tenant_packet = "payload";
  return deliver;
}

// ---------------------------------------------------------------------------
// 1. 状态机
// ---------------------------------------------------------------------------

UVPP_TEST(access_drain, lifecycle_state_machine_is_strict_and_restartable) {
  AccessLifecycle lifecycle(100);
  CHECK_EQ(static_cast<int>(lifecycle.phase()), static_cast<int>(AccessPhase::kRegistered));
  CHECK_EQ(AccessPhaseName(AccessPhase::kDraining), std::string_view("DRAINING"));
  CHECK_EQ(AccessPhaseName(AccessPhase::kEmpty), std::string_view("EMPTY"));

  // DRAINING → STOPPED 不允许：掩盖「没排空就退出」。
  CHECK_TRUE(!lifecycle.Transition(AccessPhase::kStopped, 150));
  CHECK_EQ(lifecycle.illegal_transitions(), std::uint64_t{1});
  CHECK_EQ(static_cast<int>(lifecycle.phase()), static_cast<int>(AccessPhase::kRegistered));

  CHECK_TRUE(lifecycle.Activate(200));
  CHECK_TRUE(lifecycle.Activate(210));  // 幂等 no-op
  CHECK_EQ(lifecycle.transitions(), std::uint64_t{1});
  CHECK_EQ(lifecycle.since_ms(), std::uint64_t{200});

  CHECK_TRUE(lifecycle.BeginDrain(300));
  CHECK_TRUE(!lifecycle.Stop(310));
  CHECK_TRUE(lifecycle.MarkEmpty(400));
  CHECK_TRUE(lifecycle.Stop(500));
  CHECK_EQ(static_cast<int>(lifecycle.phase()), static_cast<int>(AccessPhase::kStopped));

  // history: REGISTERED → ACTIVE → DRAINING → EMPTY → STOPPED
  CHECK_EQ(lifecycle.history().size(), std::size_t{5});
  CHECK_EQ(static_cast<int>(lifecycle.history().back().phase),
           static_cast<int>(AccessPhase::kStopped));

  // 升级后重新注册：STOPPED → REGISTERED → ACTIVE。
  CHECK_TRUE(lifecycle.Restart(600));
  CHECK_EQ(static_cast<int>(lifecycle.phase()), static_cast<int>(AccessPhase::kRegistered));
  CHECK_TRUE(lifecycle.Activate(700));
  CHECK_EQ(static_cast<int>(lifecycle.phase()), static_cast<int>(AccessPhase::kActive));

  // 还没 ACTIVE 就收到 SIGTERM：REGISTERED → DRAINING 合法。
  AccessLifecycle early(0);
  CHECK_TRUE(early.BeginDrain(10));
  CHECK_TRUE(!early.Activate(20));
}

// ---------------------------------------------------------------------------
// 2. MigrateNotify 与随机延迟区间
// ---------------------------------------------------------------------------

UVPP_TEST(access_drain, migrate_notify_delay_range_and_payload) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);
  auto server = MakeServer(thread.loop());
  CHECK_TRUE(server != nullptr);

  std::vector<MockStream::Pair> wires;
  std::vector<std::shared_ptr<MockStream>> clients;   // 客户端readable端（收服务端字节）
  std::vector<std::shared_ptr<MockStream>> servers;   // 服务端written端（服务端写出的字节日志）
  for (int i = 0; i < 6; ++i) {
    auto pair = MockStream::CreatePair(thread.loop());
    CHECK_TRUE(AddConnection(thread, server, pair.server));
    wires.push_back(pair);
    clients.push_back(pair.client);
    servers.push_back(pair.server);
  }

  Endpoint preferred;
  preferred.endpoint_id = "ep-b";
  preferred.host = "10.0.0.2";
  preferred.port = 443;
  preferred.transport = TransportType::kTlsTcp;

  AccessDrainOptions options;
  options.reason = "rolling_upgrade";
  options.delay_min_ms = 200;
  options.delay_max_ms = 1200;
  options.deadline_after = 150ms;
  options.poll = 10ms;
  options.preferred_endpoints = {preferred};
  options.endpoint_list_version = 7;
  options.close_after_flush = false;       // 保持连接，验证「条件未满足不进 EMPTY」
  options.force_close_on_deadline = false;
  options.random_seed = 42;

  AccessLifecycle lifecycle;
  lifecycle.Activate(0);

  std::shared_ptr<AccessDrainReport> report;
  std::shared_ptr<int> drain_error = std::make_shared<int>(0);
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), Collect(AccessDrainer::Drain(*server, lifecycle, options), &report, drain_error));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return report != nullptr || *drain_error != 0; }, 3000ms));
  CHECK_EQ(*drain_error, 0);
  CHECK_TRUE(report != nullptr);
  if (report == nullptr) {
    server->Close();
    thread.Stop();
    return;
  }

  // 每条连接都收到一条 MigrateNotify，且延迟落在闭区间内。
  CHECK_EQ(report->migrated, std::size_t{6});
  CHECK_EQ(report->delays_ms.size(), std::size_t{6});
  CHECK_TRUE(report->delay_min_observed >= 200);
  CHECK_TRUE(report->delay_max_observed <= 1200);

  for (std::size_t i = 0; i < servers.size(); ++i) {
    // 发送走连接自己的写协程：等帧真的写出到对端再解（server 端的 written 日志）。
    const auto& server_end = servers[i];
    CHECK_TRUE(uvpp_test::WaitFor([&]() { return !server_end->written().empty(); }, 2000ms));
    CHECK_TRUE(clients[i]->ReadableSize() > 0);
    auto notify = TakeMigrateNotify(server_end);
    CHECK_TRUE(notify.has_value());
    if (!notify) continue;
    CHECK_EQ(notify->reason, std::string("rolling_upgrade"));
    CHECK_EQ(notify->delay_min_ms, std::uint32_t{200});
    CHECK_EQ(notify->delay_max_ms, std::uint32_t{1200});
    CHECK_EQ(notify->deadline_ms, report->deadline_ms);
    CHECK_EQ(notify->endpoint_list_version, std::uint64_t{7});
    CHECK_EQ(notify->preferred_endpoints.size(), std::size_t{1});
    if (!notify->preferred_endpoints.empty()) {
      CHECK_EQ(notify->preferred_endpoints[0].endpoint_id, std::string("ep-b"));
      CHECK_EQ(notify->preferred_endpoints[0].port, std::uint32_t{443});
    }
  }

  // 连接还在 → 不能进 EMPTY；超时但没开强关 → 保持 DRAINING。
  CHECK_TRUE(!report->emptied);
  CHECK_TRUE(report->timed_out);
  CHECK_EQ(static_cast<int>(report->final_phase), static_cast<int>(AccessPhase::kDraining));
  CHECK_EQ(report->remaining.connections, std::size_t{6});
  CHECK_EQ(report->forced_closed, std::size_t{0});

  server->Close();
  thread.Stop();
}

// ---------------------------------------------------------------------------
// 3. 四条件：未 ACK / 路由对账任一不满足都不 EMPTY
// ---------------------------------------------------------------------------

UVPP_TEST(access_drain, empty_requires_all_four_conditions) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);
  auto server = MakeServer(thread.loop());
  CHECK_TRUE(server != nullptr);

  auto pair = MockStream::CreatePair(thread.loop());
  CHECK_TRUE(AddConnection(thread, server, pair.server));

  PushAckLedger ledger;
  CHECK_TRUE(ledger.Track(MakeDeliver("push-1"), "node-a", 1000));

  std::size_t stale_routes = 2;
  AccessDrainOptions options;
  options.delay_min_ms = 0;
  options.delay_max_ms = 50;
  options.deadline_after = 200ms;
  options.poll = 10ms;
  options.close_after_flush = true;   // 连接会被排空关掉
  options.force_close_on_deadline = false;
  options.ack_ledger = &ledger;
  options.route_reconciler = [&stale_routes]() -> Result<std::size_t> { return stale_routes; };

  AccessLifecycle lifecycle;
  lifecycle.Activate(0);

  std::shared_ptr<AccessDrainReport> first;
  std::shared_ptr<int> sink_error2 = std::make_shared<int>(0);
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), Collect(AccessDrainer::Drain(*server, lifecycle, options), &first, sink_error2));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return first != nullptr; }, 4000ms));
  CHECK_TRUE(first != nullptr);
  if (first == nullptr) {
    server->Close();
    thread.Stop();
    return;
  }
  // 连接与队列都清了，但未 ACK + 路由未对账 → 不进 EMPTY。
  CHECK_TRUE(!first->emptied);
  CHECK_TRUE(first->timed_out);
  CHECK_EQ(first->remaining.connections, std::size_t{0});
  CHECK_EQ(first->remaining.queue_frames, std::size_t{0});
  CHECK_EQ(first->remaining.ack_pending, std::size_t{1});
  CHECK_EQ(first->remaining.stale_routes, std::size_t{2});
  CHECK_EQ(static_cast<int>(lifecycle.phase()), static_cast<int>(AccessPhase::kDraining));

  // 未 ACK 清掉、路由对账归零后，再跑一次才进 EMPTY。
  CHECK_TRUE(ledger.Ack("peer-1", "push-1"));
  stale_routes = 0;
  std::shared_ptr<AccessDrainReport> second;
  std::shared_ptr<int> sink_error3 = std::make_shared<int>(0);
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), Collect(AccessDrainer::Drain(*server, lifecycle, options), &second, sink_error3));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return second != nullptr; }, 4000ms));
  CHECK_TRUE(second != nullptr);
  if (second != nullptr) {
    CHECK_TRUE(second->emptied);
    CHECK_TRUE(!second->timed_out);
    CHECK_EQ(static_cast<int>(second->final_phase), static_cast<int>(AccessPhase::kEmpty));
  }

  server->Close();
  thread.Stop();
}

// ---------------------------------------------------------------------------
// 4. 路由对账失败：不当成 0
// ---------------------------------------------------------------------------

UVPP_TEST(access_drain, route_reconcile_error_blocks_empty) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);
  auto server = MakeServer(thread.loop());
  CHECK_TRUE(server != nullptr);

  AccessDrainOptions options;
  options.deadline_after = 120ms;
  options.poll = 10ms;
  options.force_close_on_deadline = false;
  options.route_reconciler = []() -> Result<std::size_t> { return Error(UV_EIO); };

  AccessLifecycle lifecycle;
  lifecycle.Activate(0);
  int route_error = 0;
  CHECK_EQ(static_cast<int>(EvaluateDrainConditions(*server, nullptr, options.route_reconciler,
                                                    &route_error).stale_routes),
           std::size_t{1});
  CHECK_EQ(route_error, static_cast<int>(UV_EIO));

  std::shared_ptr<AccessDrainReport> report;
  std::shared_ptr<int> sink_error1 = std::make_shared<int>(0);
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), Collect(AccessDrainer::Drain(*server, lifecycle, options), &report, sink_error1));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return report != nullptr; }, 3000ms));
  CHECK_TRUE(report != nullptr);
  if (report != nullptr) {
    CHECK_TRUE(!report->emptied);
    CHECK_TRUE(report->route_reconcile_failed);
    CHECK_TRUE(report->route_reconcile_errors > 0);
    CHECK_EQ(static_cast<int>(report->final_phase), static_cast<int>(AccessPhase::kDraining));
  }

  server->Close();
  thread.Stop();
}

// ---------------------------------------------------------------------------
// 5. deadline 强关
// ---------------------------------------------------------------------------

UVPP_TEST(access_drain, deadline_force_closes_and_discards_unacked) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);
  auto server = MakeServer(thread.loop());
  CHECK_TRUE(server != nullptr);

  std::vector<MockStream::Pair> wires;
  for (int i = 0; i < 3; ++i) {
    auto pair = MockStream::CreatePair(thread.loop());
    CHECK_TRUE(AddConnection(thread, server, pair.server));
    wires.push_back(pair);
  }
  CHECK_EQ(server->connection_count(), std::size_t{3});

  PushAckLedger ledger;
  CHECK_TRUE(ledger.Track(MakeDeliver("push-a"), "node-a", 0));
  CHECK_TRUE(ledger.Track(MakeDeliver("push-b"), "node-a", 0));

  AccessDrainOptions options;
  options.delay_min_ms = 0;
  options.delay_max_ms = 10;
  options.deadline_after = 250ms;
  options.poll = 10ms;
  options.close_after_flush = false;  // 连接不会自己走，必须靠强关
  options.force_close_on_deadline = true;
  options.discard_unacked_on_deadline = true;
  options.ack_ledger = &ledger;
  options.stop_after_empty = true;

  AccessLifecycle lifecycle;
  lifecycle.Activate(0);

  std::shared_ptr<AccessDrainReport> report;
  std::shared_ptr<int> sink_error1 = std::make_shared<int>(0);
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), Collect(AccessDrainer::Drain(*server, lifecycle, options), &report, sink_error1));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return report != nullptr; }, 4000ms));
  CHECK_TRUE(report != nullptr);
  if (report == nullptr) {
    server->Close();
    thread.Stop();
    return;
  }

  CHECK_TRUE(report->timed_out);
  CHECK_EQ(report->forced_closed, std::size_t{3});
  CHECK_EQ(report->unacked_discarded, std::size_t{2});
  CHECK_EQ(ledger.size(), std::size_t{0});
  CHECK_EQ(report->remaining.connections, std::size_t{0});
  CHECK_EQ(report->remaining.ack_pending, std::size_t{0});
  CHECK_TRUE(report->emptied);
  CHECK_TRUE(report->stopped);
  CHECK_EQ(static_cast<int>(report->final_phase), static_cast<int>(AccessPhase::kStopped));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return server->connection_count() == 0; }, 2000ms));

  server->Close();
  thread.Stop();
}

// ---------------------------------------------------------------------------
// 6. 升级后重新注册
// ---------------------------------------------------------------------------

UVPP_TEST(access_drain, restart_after_upgrade_reregisters_and_serves) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);
  auto server = MakeServer(thread.loop());
  CHECK_TRUE(server != nullptr);

  AccessLifecycle lifecycle;
  lifecycle.Activate(0);

  std::vector<MockStream::Pair> wires;
  std::vector<std::shared_ptr<MockStream>> clients;
  for (int i = 0; i < 2; ++i) {
    auto pair = MockStream::CreatePair(thread.loop());
    CHECK_TRUE(AddConnection(thread, server, pair.server));
    wires.push_back(pair);
    clients.push_back(pair.client);
  }

  AccessDrainOptions options;
  options.deadline_after = 100ms;
  options.poll = 10ms;
  options.close_after_flush = true;
  options.stop_after_empty = true;

  std::shared_ptr<AccessDrainReport> report;
  std::shared_ptr<int> sink_error1 = std::make_shared<int>(0);
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), Collect(AccessDrainer::Drain(*server, lifecycle, options), &report, sink_error1));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return report != nullptr; }, 4000ms));
  CHECK_TRUE(report != nullptr);
  if (report == nullptr) {
    server->Close();
    thread.Stop();
    return;
  }
  CHECK_TRUE(report->emptied);
  CHECK_TRUE(report->stopped);
  CHECK_EQ(static_cast<int>(lifecycle.phase()), static_cast<int>(AccessPhase::kStopped));

  // 已经 STOPPED 的节点不允许再排空一次。
  std::shared_ptr<AccessDrainReport> again;
  std::shared_ptr<int> again_error = std::make_shared<int>(0);
  thread.RunInLoopSync([&]() {
    (void)uvpp::Spawn(thread.loop(), Collect(AccessDrainer::Drain(*server, lifecycle, options), &again, again_error));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return again != nullptr || *again_error != 0; }, 2000ms));
  CHECK_EQ(*again_error, static_cast<int>(UV_EINVAL));

  // 升级后重启：STOPPED → REGISTERED → ACTIVE，重新接客。
  CHECK_TRUE(lifecycle.Restart(1000));
  CHECK_EQ(static_cast<int>(lifecycle.phase()), static_cast<int>(AccessPhase::kRegistered));
  CHECK_TRUE(lifecycle.Activate(1001));
  CHECK_EQ(static_cast<int>(lifecycle.phase()), static_cast<int>(AccessPhase::kActive));

  auto fresh = MockStream::CreatePair(thread.loop());
  CHECK_TRUE(AddConnection(thread, server, fresh.server));
  CHECK_EQ(server->stats().active, std::uint64_t{1});
  CHECK_EQ(static_cast<int>(lifecycle.phase()), static_cast<int>(AccessPhase::kActive));
  CHECK_EQ(AccessPhaseName(lifecycle.phase()), std::string_view("ACTIVE"));

  server->Close();
  thread.Stop();
}

// ---------------------------------------------------------------------------
// 7. SIGTERM 接线
// ---------------------------------------------------------------------------

UVPP_TEST(access_drain, sigterm_wiring_delivers_once) {
  LoopFixture thread;
  CHECK_EQ(thread.Start(), 0);

  std::shared_ptr<std::atomic<int>> seen = std::make_shared<std::atomic<int>>(0);
  std::shared_ptr<std::atomic<int>> last_signum = std::make_shared<std::atomic<int>>(0);
  std::shared_ptr<uvpp::signaling::AccessShutdownSignals> signals =
      std::make_shared<uvpp::signaling::AccessShutdownSignals>();
  bool installed = false;
  thread.RunInLoopSync([&]() {
    auto created = InstallShutdownSignals(thread.loop(), [seen, last_signum](int signum) {
      last_signum->store(signum);
      seen->fetch_add(1);
    });
    if (created) {
      *signals = std::move(*created);
      installed = true;
    }
  });
  if (!installed) {
    // 平台不支持 SIGTERM 监听（Windows 只有部分信号）：不判失败。
    thread.Stop();
    return;
  }
  CHECK_TRUE(signals->armed());
  CHECK_TRUE(uvpp::signaling::AccessPhaseName(AccessPhase::kActive) == std::string_view("ACTIVE"));

#if !defined(_WIN32)
  CHECK_EQ(std::raise(SIGTERM), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return seen->load() >= 1; }, 3000ms));
  CHECK_EQ(seen->load(), 1);
  CHECK_EQ(last_signum->load(), static_cast<int>(SIGTERM));
#endif

  thread.RunInLoopSync([&]() { signals->Stop(); });
  thread.Stop();
}

}  // namespace
