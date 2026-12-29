// v5.76.0: signaling 集群化（S6）—— 键名、总线、共享离线队列、准入与排空。
//
// 覆盖不依赖真实 Redis 的部分（OFF 构型也跑）：
//   1. 键名与常量（`sig:route` / `sig:bus` / `sig:offline` / `sig:sess`）与 kSessionMoved；
//   2. `MemoryBus` + `MemoryBusLink` + `ClusterBusInbox`：原始 Envelope 字节经 `sig:bus`
//      频道注入对端 `ClusterRouter`，坏帧只计数不搞挂总线；
//   3. `MemoryOfflineStore`：上限 200 条（超限丢最旧）与 TTL；
//   4. `ServerDependencies::offline`：无活会话的可靠帧落共享队列，登录后按 seq 重放并清空；
//   5. `SelectAdmissionTarget`：本节点满时选利用率最低的未满节点，不新增拒绝路径；
//   6. `ClusterDrainer::Drain`：摘注册 → 重定向在线客户端 → 等待会话归零，超时报 timed_out。
//
// SPDX-License-Identifier: MIT

#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/uvpp.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;

using uvpp::Endpoint;
using uvpp::Error;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::signaling::Client;
using uvpp::signaling::ClientId;
using uvpp::signaling::ClientOptions;
using uvpp::signaling::ClusterBusInbox;
using uvpp::signaling::ClusterDrainer;
using uvpp::signaling::ClusterKeys;
using uvpp::signaling::ClusterOptions;
using uvpp::signaling::ClusterRouter;
using uvpp::signaling::DrainOptions;
using uvpp::signaling::DrainReport;
using uvpp::signaling::Envelope;
using uvpp::signaling::Forward;
using uvpp::signaling::MemoryBus;
using uvpp::signaling::MemoryBusLink;
using uvpp::signaling::MemoryClientStore;
using uvpp::signaling::MemoryOfflineStore;
using uvpp::signaling::MemoryRoutingStore;
using uvpp::signaling::Message;
using uvpp::signaling::MessageType;
using uvpp::signaling::NodeCapacity;
using uvpp::signaling::Notify;
using uvpp::signaling::NotifyEvent;
using uvpp::signaling::SelectAdmissionTarget;
using uvpp::signaling::Server;
using uvpp::signaling::ServerDependencies;
using uvpp::signaling::ServerOptions;
using uvpp::signaling::ServiceChain;
using uvpp::signaling::SessionId;
using uvpp::signaling::SnowflakeIds;
using uvpp::signaling::Status;
using uvpp::signaling::ToString;

constexpr int kPending = -1000000;

class TestAuth final : public uvpp::signaling::AuthVerifier {
 public:
  Task<Result<uvpp::signaling::UserId>> Verify(std::string_view token,
                                               const ClientId* claimed) override {
    (void)claimed;
    if (token.rfind("good:", 0) != 0) {
      co_return Error(UV_EACCES);
    }
    co_return uvpp::signaling::UserId{std::string(token.substr(5))};
  }
};

Envelope ProbeFrame(std::uint32_t seq) {
  Notify notify;
  notify.file_id = "https://cdn.example.com/a.mp4";
  notify.block_id = 7;
  notify.event = NotifyEvent::kAdded;
  notify.owner = ClientId::FromUint64(0x77);
  notify.seq = seq;
  Envelope envelope = uvpp::signaling::MakeEnvelope(Message{notify});
  envelope.flags = uvpp::signaling::flags::kReliable;
  return envelope;
}

struct ConnectState {
  uvpp_test::Cell<int> status{kPending};
  ClientId client_id;
};

Task<void> DoConnect(std::shared_ptr<Client> client, ConnectState* state) {
  auto connected = co_await client->Connect();
  if (!connected) {
    state->status = connected.error();
    co_return;
  }
  state->client_id = client->client_id();
  state->status = 0;
  co_return;
}

struct ReceiveState {
  uvpp_test::Cell<int> status{kPending};
  std::uint32_t seq = 0;
  std::uint32_t block_id = 0;
};

Task<void> DoReceive(std::shared_ptr<Client> client, ReceiveState* state) {
  uvpp::Deadline deadline(uvpp::Loop::Current(), 5s);
  auto envelope = co_await client->Receive(deadline.Token());
  if (!envelope) {
    state->status = envelope.error();
    co_return;
  }
  auto parsed = uvpp::signaling::ParseMessage(*envelope);
  if (!parsed) {
    state->status = UV_EPROTO;
    co_return;
  }
  if (auto* notify = std::get_if<Notify>(&*parsed)) {
    state->seq = notify->seq;
    state->block_id = notify->block_id;
    state->status = 0;
  } else {
    state->status = -1;
  }
  co_return;
}

Task<void> DoClose(std::shared_ptr<Client> client, uvpp_test::Cell<int>* done) {
  auto closed = co_await client->Close();
  *done = closed ? 0 : closed.error();
  co_return;
}

// 带出 Server 指针的启动器（上面的简化版返回端口，这个给需要直接操作的用例）。
struct RunningNode {
  std::shared_ptr<Server> server;
  std::shared_ptr<ServiceChain> chain;
  unsigned short port = 0;
  int status = 0;

  bool Start(LoopThread& thread, const std::string& node, std::shared_ptr<MemoryRoutingStore> routing,
             std::shared_ptr<MemoryOfflineStore> offline) {
    thread.RunInLoopSync([&]() {
      auto chain = ServiceChain::Create({});
      if (!chain) {
        status = chain.error();
        return;
      }
      ServerOptions options;
      options.bind = Endpoint::LoopbackIpv4(0);
      options.node = node;
      options.heartbeat = 200ms;
      options.idle_timeout = 10s;
      ServerDependencies deps;
      deps.clients = std::make_shared<MemoryClientStore>();
      deps.routing = routing ? routing : std::make_shared<MemoryRoutingStore>();
      deps.offline = offline;
      deps.ids = std::make_shared<SnowflakeIds>(1);
      deps.auth = std::make_shared<TestAuth>();
      deps.service = *chain;
      auto created = Server::Create(thread.loop(), options, deps);
      if (!created) {
        status = created.error();
        return;
      }
      server = *created;
      this->chain = *chain;
      port = server->local_endpoint().port();
      UVPP_GO(thread.loop(), server->Serve());
    });
    return status == 0 && server != nullptr;
  }
};

std::shared_ptr<Client> MakeClient(LoopThread& thread, unsigned short port,
                                   const ClientId& existing = {}) {
  std::shared_ptr<Client> client;
  thread.RunInLoopSync([&]() {
    ClientOptions options;
    options.server = Endpoint::LoopbackIpv4(port);
    options.token = "good:alice";
    options.device_hint = "dev-a";
    options.request_timeout = 3s;
    options.client_id = existing;
    auto created = Client::Create(thread.loop(), options);
    if (created) {
      client = *created;
    }
  });
  return client;
}

}  // namespace


Task<void> RecordPayload(std::string_view bytes, uvpp_test::Cell<int>* seen,
                         uvpp_test::Guarded<std::string>* payload) {
  payload->with([&](std::string& value) { value = std::string(bytes); });
  *seen = 0;
  co_return;
}

Task<void> SendViaBusLink(std::shared_ptr<MemoryBus> bus, uvpp_test::Cell<int>* sends) {
  auto link = MemoryBusLink::Create(bus, "node-a");
  if (!link) {
    *sends = link.error();
    co_return;
  }
  if ((*link)->node() != "node-a" || !(*link)->connected()) {
    *sends = UV_EIO;
    co_return;
  }
  auto sent = co_await (*link)->Send(ProbeFrame(9));
  *sends = sent ? 0 : sent.error();
  co_return;
}

Task<void> PublishOrphanOrGarbage(std::shared_ptr<MemoryBus> bus, std::string node,
                                  std::string payload, uvpp_test::Cell<int>* out) {
  auto published = co_await bus->Publish(node, payload);
  *out = published ? 0 : published.error();
  co_return;
}

Task<void> PublishForward(std::shared_ptr<MemoryBus> bus, ClientId target, uvpp_test::Cell<int>* out) {
  Forward forward;
  forward.target = target;
  forward.origin = "node-a";
  forward.inner = ProbeFrame(7);
  Envelope outer = uvpp::signaling::MakeEnvelope(Message{forward});
  outer.flags = 0;
  auto link = MemoryBusLink::Create(bus, "node-b");
  if (!link) {
    *out = link.error();
    co_return;
  }
  auto sent = co_await (*link)->Send(outer);
  *out = sent ? 0 : sent.error();
  co_return;
}

Task<void> OfflineBoundedScenario(std::shared_ptr<MemoryOfflineStore> store, ClientId client,
                                  uvpp_test::Cell<int>* push_result,
                                  uvpp_test::Cell<std::size_t>* size_after,
                                  uvpp_test::Cell<int>* replay_result,
                                  uvpp_test::Guarded<std::vector<std::uint32_t>>* seqs,
                                  uvpp_test::Cell<int>* clear_result) {
  for (std::uint32_t i = 0; i < 5; ++i) {
    auto pushed = co_await store->Push(client, ProbeFrame(i));
    if (!pushed) {
      *push_result = pushed.error();
      co_return;
    }
  }
  *push_result = 0;
  *size_after = store->Size(client);
  auto replay = co_await store->Replay(client, 200);
  if (!replay) {
    *replay_result = replay.error();
    co_return;
  }
  *replay_result = 0;
  std::vector<std::uint32_t> got;
  for (const auto& frame : *replay) {
    auto parsed = uvpp::signaling::ParseMessage(frame);
    if (!parsed) {
      *replay_result = UV_EPROTO;
      co_return;
    }
    auto* notify = std::get_if<Notify>(&*parsed);
    if (notify != nullptr) {
      got.push_back(notify->seq);
    }
  }
  seqs->with([&](std::vector<std::uint32_t>& value) { value = got; });
  auto cleared = co_await store->Clear(client);
  *clear_result = cleared ? 0 : cleared.error();
  co_return;
}

Task<void> OfflineZeroTtlScenario(std::shared_ptr<MemoryOfflineStore> store, ClientId client,
                                  uvpp_test::Cell<int>* out) {
  auto pushed = co_await store->Push(client, ProbeFrame(1));
  if (!pushed) {
    *out = pushed.error();
    co_return;
  }
  co_await uvpp::SleepFor(2ms);
  auto replayed = co_await store->Replay(client, 10);
  if (!replayed) {
    *out = replayed.error();
    co_return;
  }
  *out = replayed->empty() ? 0 : -1;
  co_return;
}

Task<void> DeliverSharedFrame(Server* server, ClientId client, uvpp_test::Cell<int>* delivered) {
  auto result = co_await server->DeliverFrame(client, ProbeFrame(11));
  *delivered = result ? static_cast<int>(*result) : result.error();
  co_return;
}

Task<void> DrainScenario(Server* server, DrainOptions options, uvpp_test::Cell<int>* status,
                         uvpp_test::Guarded<DrainReport>* report) {
  auto drained = co_await ClusterDrainer::Drain(*server, std::move(options));
  if (!drained) {
    *status = drained.error();
    co_return;
  }
  report->with([&](DrainReport& value) { value = *drained; });
  *status = 0;
  co_return;
}

// ---------------------------------------------------------------------------
// 1. 键名 / 常量 / 状态码
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_cluster, keys_and_constants) {
  const ClientId client = ClientId::FromUint64(0x0102030405060708ull);
  SessionId session;
  for (std::size_t i = 0; i < session.bytes.size(); ++i) {
    session.bytes[i] = static_cast<std::uint8_t>(i + 1);
  }
  ClusterKeys keys;
  CHECK_TRUE(keys.Route(client) == "sig:route:" + client.ToString());
  CHECK_TRUE(keys.Bus("node-a") == "sig:bus:node-a");
  CHECK_TRUE(keys.Offline(client) == "sig:offline:" + client.ToString());
  CHECK_TRUE(keys.Session(session) == "sig:sess:" + session.ToString());

  ClusterKeys custom;
  custom.prefix = "uvpp-test";
  CHECK_TRUE(custom.Route(client) == "uvpp-test:route:" + client.ToString());
  CHECK_TRUE(custom.Bus("node-b") == "uvpp-test:bus:node-b");

  CHECK_EQ(uvpp::signaling::kClusterRouteTtl.count(), 60'000);
  CHECK_EQ(uvpp::signaling::kClusterRouteRefresh.count(), 20'000);
  CHECK_EQ(uvpp::signaling::kClusterOfflineLimit, 200u);
  CHECK_EQ(uvpp::signaling::kClusterOfflineTtl.count(), 15 * 60'000);
  CHECK_EQ(uvpp::signaling::kClusterDrainTimeout.count(), 10'000);
  CHECK_TRUE(Status::kSessionMoved == static_cast<Status>(4009));
  CHECK_EQ(std::string(ToString(Status::kSessionMoved)), std::string("session_moved"));
}

// ---------------------------------------------------------------------------
// 2. 内存总线 + PeerLink + 收件箱
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_cluster, memory_bus_publish_subscribe) {
  LoopThread thread("uvpp.cluster.bus");
  CHECK_EQ(thread.Start(), 0);

  auto bus = std::make_shared<MemoryBus>();
  uvpp_test::Cell<int> seen{kPending};
  uvpp_test::Guarded<std::string> payload;
  bus->Subscribe("node-a", [&seen, &payload](std::string_view bytes) {
    return RecordPayload(bytes, &seen, &payload);
  });
  CHECK_TRUE(bus->subscribed("node-a"));
  CHECK_EQ(bus->subscriber_count(), 1u);

  uvpp_test::Cell<int> sends{kPending};
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), SendViaBusLink(bus, &sends)); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return sends.get() != kPending; }, 5s));
  CHECK_EQ(sends.get(), 0);
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return seen.get() != kPending; }, 5s));
  CHECK_EQ(seen.get(), 0);

  // 载荷就是 Envelope 原样字节：解码后能还原成一整帧。
  Envelope decoded;
  const std::string wire = payload.with([](const std::string& value) { return value; });
  auto consumed = uvpp::signaling::DecodeFrame(wire, &decoded);
  CHECK_TRUE(consumed);
  CHECK_EQ(*consumed, wire.size());
  CHECK_TRUE(decoded.type == MessageType::kNotify);

  // 没有订阅者的频道：发布成功（0 订阅者不是失败）。
  uvpp_test::Cell<int> orphan{kPending};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), PublishOrphanOrGarbage(bus, "node-z", "x", &orphan));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return orphan.get() != kPending; }, 5s));
  CHECK_EQ(orphan.get(), 0);

  bus->Unsubscribe("node-a");
  CHECK_TRUE(!bus->subscribed("node-a"));
  CHECK_TRUE(!MemoryBusLink::Create(nullptr, "node-a"));
  CHECK_TRUE(!MemoryBusLink::Create(bus, ""));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling_cluster, bus_inbox_injects_into_cluster_router) {
  LoopThread thread("uvpp.cluster.inbox");
  CHECK_EQ(thread.Start(), 0);

  auto routing = std::make_shared<MemoryRoutingStore>();
  RunningNode node;
  CHECK_TRUE(node.Start(thread, "node-b", routing, nullptr));

  std::shared_ptr<Client> client = MakeClient(thread, node.port);
  CHECK_TRUE(client != nullptr);
  ConnectState connect;
  UVPP_GO(thread.loop(), DoConnect(client, &connect));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connect.status.get() != kPending; }, 10s));
  CHECK_EQ(connect.status.get(), 0);
  const ClientId target = connect.client_id;

  auto bus = std::make_shared<MemoryBus>();
  auto router_holder = std::make_shared<std::shared_ptr<ClusterRouter>>();
  auto inbox_holder = std::make_shared<std::shared_ptr<ClusterBusInbox>>();
  uvpp_test::Cell<int> ready{kPending};
  thread.RunInLoopSync([&]() {
    ClusterOptions options;
    options.node = "node-b";
    options.routing = routing;
    auto router = ClusterRouter::Create(options, node.server);
    if (!router) {
      ready = router.error();
      return;
    }
    *router_holder = *router;
    node.chain->Add(*router);
    auto inbox = ClusterBusInbox::Create(bus, "node-b", *router);
    if (!inbox) {
      ready = inbox.error();
      return;
    }
    if (!(*inbox)->attached()) {
      ready = UV_EIO;
      return;
    }
    *inbox_holder = *inbox;
    ready = 0;
  });
  CHECK_EQ(ready.get(), 0);
  CHECK_TRUE(bus->subscribed("node-b"));

  ReceiveState received;
  UVPP_GO(thread.loop(), DoReceive(client, &received));
  uvpp_test::Cell<int> published{kPending};
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), PublishForward(bus, target, &published)); });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return published.get() != kPending; }, 5s));
  CHECK_EQ(published.get(), 0);
  uvpp_test::WaitFor([&]() { return received.status.get() != kPending; }, 500ms);
  CHECK_EQ((*inbox_holder)->received(), 1u);
  CHECK_EQ((*inbox_holder)->malformed(), 0u);
  CHECK_EQ((*inbox_holder)->injected(), 1u);
  CHECK_EQ((*router_holder)->stats().inbound, 1u);
  CHECK_EQ(received.status.get(), 0);
  CHECK_EQ(received.seq, 7u);
  CHECK_EQ(received.block_id, 7u);

  // 坏载荷（不是恰好一帧）：计数但不让发布失败。
  uvpp_test::Cell<int> garbage{kPending};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), PublishOrphanOrGarbage(bus, "node-b", "not-a-frame", &garbage));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return garbage.get() != kPending; }, 5s));
  CHECK_EQ(garbage.get(), 0);

  uvpp_test::Cell<int> closed{kPending};
  UVPP_GO(thread.loop(), DoClose(client, &closed));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return closed.get() != kPending; }, 5s));
  thread.RunInLoopSync([&]() { node.server->Close(); });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 3. 共享离线队列（内存版）
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_cluster, memory_offline_store_bounded_and_ttl) {
  LoopThread thread("uvpp.cluster.offline");
  CHECK_EQ(thread.Start(), 0);

  auto store = std::make_shared<MemoryOfflineStore>(3, 15min);
  const ClientId client = ClientId::FromUint64(0x42);
  uvpp_test::Cell<int> push_result{kPending};
  uvpp_test::Cell<std::size_t> size_after{0};
  uvpp_test::Cell<int> replay_result{kPending};
  uvpp_test::Guarded<std::vector<std::uint32_t>> seqs;
  uvpp_test::Cell<int> clear_result{kPending};

  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), OfflineBoundedScenario(store, client, &push_result, &size_after,
                                                 &replay_result, &seqs, &clear_result));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return clear_result.get() != kPending; }, 5s));
  CHECK_EQ(push_result.get(), 0);
  // 上限 3：超了丢最旧，保留 seq 2/3/4。
  CHECK_EQ(size_after.get(), 3u);
  CHECK_EQ(replay_result.get(), 0);
  const auto got = seqs.with([](const std::vector<std::uint32_t>& value) { return value; });
  CHECK_EQ(got.size(), 3u);
  if (got.size() == 3u) {
    CHECK_EQ(got[0], 2u);
    CHECK_EQ(got[1], 3u);
    CHECK_EQ(got[2], 4u);
  }
  CHECK_EQ(clear_result.get(), 0);
  CHECK_EQ(store->Size(client), 0u);

  // TTL = 0：入队后立刻过期（验证按时间过滤，不是按条数）。
  auto zero_ttl = std::make_shared<MemoryOfflineStore>(200, 0ms);
  uvpp_test::Cell<int> expired_check{kPending};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), OfflineZeroTtlScenario(zero_ttl, client, &expired_check));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return expired_check.get() != kPending; }, 5s));
  CHECK_EQ(expired_check.get(), 0);

  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling_cluster, shared_offline_store_replays_on_login) {
  LoopThread thread("uvpp.cluster.replay");
  CHECK_EQ(thread.Start(), 0);

  auto routing = std::make_shared<MemoryRoutingStore>();
  auto offline = std::make_shared<MemoryOfflineStore>();
  RunningNode node;
  CHECK_TRUE(node.Start(thread, "node-a", routing, offline));

  std::shared_ptr<Client> first = MakeClient(thread, node.port);
  CHECK_TRUE(first != nullptr);
  ConnectState connect1;
  UVPP_GO(thread.loop(), DoConnect(first, &connect1));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connect1.status.get() != kPending; }, 10s));
  CHECK_EQ(connect1.status.get(), 0);
  const ClientId client_id = connect1.client_id;

  uvpp_test::Cell<int> closed{kPending};
  UVPP_GO(thread.loop(), DoClose(first, &closed));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return closed.get() != kPending; }, 5s));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return node.server->session_count() == 0; }, 5s));

  // 断线期间：可靠帧落到共享离线队列（而不是本节点内存队列）。
  uvpp_test::Cell<int> delivered{kPending};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), DeliverSharedFrame(node.server.get(), client_id, &delivered));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return delivered.get() != kPending; }, 5s));
  CHECK_EQ(delivered.get(), static_cast<int>(Server::Delivery::kQueued));
  CHECK_EQ(offline->Size(client_id), 1u);

  // 同一个 ClientId 重登：握手阶段按 seq 有界重放并清空共享队列。
  std::shared_ptr<Client> second = MakeClient(thread, node.port, client_id);
  CHECK_TRUE(second != nullptr);
  ConnectState connect2;
  UVPP_GO(thread.loop(), DoConnect(second, &connect2));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connect2.status.get() != kPending; }, 10s));
  CHECK_EQ(connect2.status.get(), 0);
  CHECK_EQ(connect2.client_id.ToString(), client_id.ToString());

  ReceiveState received;
  UVPP_GO(thread.loop(), DoReceive(second, &received));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return received.status.get() != kPending; }, 5s));
  CHECK_EQ(received.status.get(), 0);
  CHECK_EQ(received.seq, 11u);
  CHECK_EQ(offline->Size(client_id), 0u);

  uvpp_test::Cell<int> closed2{kPending};
  UVPP_GO(thread.loop(), DoClose(second, &closed2));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return closed2.get() != kPending; }, 5s));
  thread.RunInLoopSync([&]() { node.server->Close(); });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 4. 容量准入
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_cluster, admission_selects_least_loaded_node) {
  NodeCapacity local{"node-a", 10, 100};
  // 本节点未满：留在本节点，不做无谓迁移。
  CHECK_TRUE(SelectAdmissionTarget(local, {{"node-b", 0, 100}}).empty());
  // capacity == 0 = 不限容量，永远未满。
  CHECK_TRUE(SelectAdmissionTarget({"node-a", 999, 0}, {{"node-b", 0, 100}}).empty());

  // 本节点满了：选利用率最低且还有余量的节点。
  local = {"node-a", 100, 100};
  const std::vector<NodeCapacity> candidates = {
      {"node-b", 90, 100},  // 0.90
      {"node-c", 20, 100},  // 0.20  ← 选它
      {"node-d", 50, 50},   // 满
      {"node-e", 0, 0},     // 不限容量但容量 0：不是可重定向目标
  };
  CHECK_EQ(SelectAdmissionTarget(local, candidates), std::string("node-c"));

  // 利用率相同按节点名稳定排序。
  CHECK_EQ(SelectAdmissionTarget(local, {{"node-z", 10, 100}, {"node-m", 20, 200}}),
           std::string("node-m"));

  // 所有候选都满：返回空（不新增拒绝路径，由调用方按既有策略处理）。
  CHECK_TRUE(SelectAdmissionTarget(local, {{"node-b", 100, 100}, {"node-c", 10, 10}}).empty());
  CHECK_TRUE(SelectAdmissionTarget(local, {}).empty());
}

// ---------------------------------------------------------------------------
// 5. 优雅排空
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_cluster, drainer_redirects_clients_and_times_out) {
  LoopThread thread("uvpp.cluster.drain");
  CHECK_EQ(thread.Start(), 0);

  auto routing = std::make_shared<MemoryRoutingStore>();
  RunningNode node;
  CHECK_TRUE(node.Start(thread, "node-a", routing, nullptr));

  std::shared_ptr<Client> client = MakeClient(thread, node.port);
  CHECK_TRUE(client != nullptr);
  ConnectState connect;
  UVPP_GO(thread.loop(), DoConnect(client, &connect));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connect.status.get() != kPending; }, 10s));
  CHECK_EQ(connect.status.get(), 0);

  uvpp_test::Cell<int> deregistered{0};
  uvpp_test::Cell<int> drain_status{kPending};
  uvpp_test::Guarded<DrainReport> report;
  DrainOptions drain_options;
  drain_options.redirect_to = "node-b";
  drain_options.on_deregister = [&]() { deregistered = 1; };
  drain_options.timeout = 500ms;
  drain_options.poll = 5ms;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), DrainScenario(node.server.get(), drain_options, &drain_status, &report));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return drain_status.get() != kPending; }, 5s));
  CHECK_EQ(drain_status.get(), 0);
  CHECK_EQ(deregistered.get(), 1);
  const DrainReport redirected = report.with([](const DrainReport& value) { return value; });
  CHECK_TRUE(redirected.deregistered);
  CHECK_EQ(redirected.redirected, 1u);
  CHECK_EQ(redirected.failed, 0u);
  CHECK_EQ(redirected.remaining, 0u);
  CHECK_TRUE(!redirected.timed_out);

  uvpp_test::Cell<int> closed{kPending};
  UVPP_GO(thread.loop(), DoClose(client, &closed));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return closed.get() != kPending; }, 5s));

  // 选不到目标节点：不计 redirected，等待超时后把仍在线的会话数报出来。
  std::shared_ptr<Client> stuck = MakeClient(thread, node.port);
  CHECK_TRUE(stuck != nullptr);
  ConnectState connect2;
  UVPP_GO(thread.loop(), DoConnect(stuck, &connect2));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return connect2.status.get() != kPending; }, 10s));
  CHECK_EQ(connect2.status.get(), 0);

  uvpp_test::Cell<int> drain2_status{kPending};
  uvpp_test::Guarded<DrainReport> report2;
  DrainOptions drain2_options;
  drain2_options.timeout = 20ms;
  drain2_options.poll = 5ms;
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(),
            DrainScenario(node.server.get(), drain2_options, &drain2_status, &report2));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return drain2_status.get() != kPending; }, 5s));
  CHECK_EQ(drain2_status.get(), 0);
  const DrainReport failed = report2.with([](const DrainReport& value) { return value; });
  CHECK_EQ(failed.redirected, 0u);
  CHECK_EQ(failed.failed, 1u);
  CHECK_EQ(failed.remaining, 1u);
  CHECK_TRUE(failed.timed_out);

  uvpp_test::Cell<int> closed2{kPending};
  UVPP_GO(thread.loop(), DoClose(stuck, &closed2));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return closed2.get() != kPending; }, 5s));
  thread.RunInLoopSync([&]() { node.server->Close(); });
  thread.Stop();
  thread.Join();
}