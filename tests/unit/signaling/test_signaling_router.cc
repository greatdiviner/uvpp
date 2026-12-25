// signaling: 跨节点投递（v3.35）—— `Router` / `LocalRouter` / `ClusterRouter` / `neg_id` 归属。
//
// 这一版把"集群"从计划变成契约，用例守的是三条：
//
//   * **投递语义三分**（本节点会话 / 交给对端链路 / 哪儿都投不出去）：三种结果对应
//     三种完全不同的处置，混成一个 bool 就没法在业务层区分"重试"和"换节点"。
//   * **`neg_id` 必须编进归属节点**：跨节点协商的挂起项只在发起方节点上，而应答要配上
//     那条已发出的请求还得靠发起方的 `request_id`——只有归属节点知道它。没有归属编码，
//     一条跨节点协商只能等到超时（在业务上表现为"打洞失败"，最难查的那种误诊）。
//   * **链路质量按 node + peer 两个标签导出**：v3.34 把这一项推迟，就是因为没有对端
//     标识的聚合 rtt 既不能定位链路，也不能决定该摘哪一条。
//
// 拓扑在**一个 loop 上跑两个节点**：两个独立的 `Server`（各自的会话表、各自的存储实例）
// 只靠共享台账 + 对端链路连起来（与 `signaling.migration_*` 的写法一致）。跨 loop 的
// 竞态会把这类用例变成 flake，而这里要证的是"路由决策对不对"。
//
// 纪律：`CHECK_*` 只在测试线程上调——loop 线程里抛 `Failure` 会打到 `std::terminate`，
// 所以 RunInLoopSync 的 lambda 只写 `Cell`/出参，断言都在外面。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/core/tlv.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Error;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::signaling::Client;
using uvpp::signaling::ClientId;
using uvpp::signaling::ClientOptions;
using uvpp::signaling::ClientPeerLink;
using uvpp::signaling::ClusterOptions;
using uvpp::signaling::ClusterRouter;
using uvpp::signaling::Envelope;
using uvpp::signaling::LinkQuality;
using uvpp::signaling::LocalRouter;
using uvpp::signaling::MakeNegId;
using uvpp::signaling::MemoryClientStore;
using uvpp::signaling::MemoryRoutingStore;
using uvpp::signaling::Message;
using uvpp::signaling::MessageType;
using uvpp::signaling::NegIdOwner;
using uvpp::signaling::NegIdOwnedBy;
using uvpp::signaling::Negotiate;
using uvpp::signaling::NegotiateAnswer;
using uvpp::signaling::NegotiationClient;
using uvpp::signaling::NegotiationOptions;
using uvpp::signaling::NegotiationService;
using uvpp::signaling::NegotiationStats;
using uvpp::signaling::NodeSnapshot;
using uvpp::signaling::Notify;
using uvpp::signaling::NotifyEvent;
using uvpp::signaling::PackSnapshot;
using uvpp::signaling::ParseSnapshot;
using uvpp::signaling::RouterStats;
using uvpp::signaling::Server;
using uvpp::signaling::ServerDependencies;
using uvpp::signaling::ServerOptions;
using uvpp::signaling::ServiceChain;
using uvpp::signaling::SnowflakeIds;
using uvpp::signaling::Status;
using uvpp::signaling::ToPrometheus;

constexpr int kPending = 1 << 30;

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

/// 一条"可投递"的帧：`notify` 带可靠位，编解码与真实业务消息走同一条路。
Envelope MakeProbeFrame(std::uint32_t seq, std::uint8_t delivery_flags) {
  Notify notify;
  notify.file_id = "https://cdn.example.com/a.mp4";
  notify.block_id = 1;
  notify.event = NotifyEvent::kAdded;
  notify.owner = ClientId::FromUint64(0x77);
  notify.seq = seq;
  Envelope envelope = uvpp::signaling::MakeEnvelope(Message{notify});
  envelope.flags = delivery_flags;
  return envelope;
}

Task<void> ConnectInto(std::shared_ptr<Client> client, ClientId* id, uvpp_test::Cell<int>* status) {
  auto connected = co_await client->Connect();
  if (!connected) {
    *status = connected.error();
    co_return;
  }
  *id = client->client_id();
  *status = 0;
}

Task<void> CloseInto(std::shared_ptr<Client> client, uvpp_test::Cell<int>* done) {
  auto closed = co_await client->Close();
  *done = closed ? 0 : closed.error();
}

void CloseClient(LoopThread& thread, const std::shared_ptr<Client>& client) {
  if (!client) {
    return;
  }
  uvpp_test::Cell<int> done{kPending};
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), CloseInto(client, &done)); });
  uvpp_test::WaitFor([&]() { return done != kPending; }, 5s);
}

// ---------------------------------------------------------------------------
// 1. `neg_id` 的归属编码：纯函数，不碰 loop
// ---------------------------------------------------------------------------

UVPP_TEST(router, neg_id_owner_encoding) {
  CHECK_TRUE(MakeNegId("node-a", "00ff") == "node-a/00ff");
  // 归属含分隔符 = 解析会变成猜谜，构造期直接失败而不是产出一个"看起来能用"的串。
  CHECK_TRUE(MakeNegId("no/de", "x").empty());
  CHECK_TRUE(MakeNegId("", "x").empty());
  CHECK_TRUE(MakeNegId("node-a", "").empty());

  const std::string id = MakeNegId("node-a", "abc");
  CHECK_TRUE(NegIdOwner(id) == "node-a");
  CHECK_TRUE(NegIdOwnedBy(id, "node-a"));
  // 精确前缀：`node-a` 与 `node-ab` 必须分得开，否则应答会被错误的节点认领后静默丢掉。
  CHECK_TRUE(!NegIdOwnedBy(id, "node-ab"));
  CHECK_TRUE(!NegIdOwnedBy(id, "node"));
  CHECK_TRUE(NegIdOwnedBy("node-a/x/y", "node-a"));

  // 老格式（v3.34 及以前：16 hex）：没有归属 → 谁都不该"顺手"认领它。
  const std::string legacy = "0123456789abcdef";
  CHECK_TRUE(NegIdOwner(legacy).empty());
  CHECK_TRUE(!NegIdOwnedBy(legacy, "node-a"));
}

// ---------------------------------------------------------------------------
// 2. `forward` 的线格式：内层必须是一整帧
// ---------------------------------------------------------------------------

UVPP_TEST(router, forward_frame_round_trips) {
  uvpp::signaling::Forward forward;
  forward.target = ClientId::FromUint64(0x1122334455667788ull);
  forward.origin = "node-a";
  forward.inner.type = MessageType::kNegotiateAnswer;
  forward.inner.flags = uvpp::signaling::flags::kResponse;
  forward.inner.request_id = 41;
  forward.inner.body = "inner-body";

  const Envelope envelope = uvpp::signaling::MakeEnvelope(Message{forward});
  CHECK_TRUE(envelope.type == MessageType::kForward);

  std::string wire;
  uvpp::signaling::EncodeFrame(envelope, &wire);
  Envelope decoded;
  auto consumed = uvpp::signaling::DecodeFrame(wire, &decoded);
  CHECK_TRUE(consumed);
  CHECK_EQ(*consumed, wire.size());

  auto parsed = uvpp::signaling::ParseMessage(decoded);
  CHECK_TRUE(parsed);
  auto* got = std::get_if<uvpp::signaling::Forward>(&*parsed);
  CHECK_TRUE(got != nullptr);
  if (got == nullptr) {
    return;
  }
  // 头字段一位都不能丢：丢了 `request_id` 的应答在发起方看来只是一条无处配对的推送。
  CHECK_TRUE(got->target == forward.target);
  CHECK_TRUE(got->origin == "node-a");
  CHECK_TRUE(got->inner.type == MessageType::kNegotiateAnswer);
  CHECK_TRUE(got->inner.request_id == 41u);
  CHECK_TRUE((got->inner.flags & uvpp::signaling::flags::kResponse) != 0);
  CHECK_TRUE(got->inner.body == "inner-body");

  // 节点级帧：`target` 为空是合法形状（收件人是节点本身）。
  uvpp::signaling::Forward to_node;
  to_node.origin = "node-b";
  to_node.inner.type = MessageType::kNegotiateCancel;
  auto node_envelope = uvpp::signaling::MakeEnvelope(Message{to_node});
  auto node_parsed = uvpp::signaling::ParseMessage(node_envelope);
  CHECK_TRUE(node_parsed);
  auto* node_forward = std::get_if<uvpp::signaling::Forward>(&*node_parsed);
  CHECK_TRUE(node_forward != nullptr);
  if (node_forward != nullptr) {
    CHECK_TRUE(!node_forward->target.valid());
    CHECK_TRUE(node_forward->inner.type == MessageType::kNegotiateCancel);
  }

  // 内层不是一整帧 = 这条转发坏了。静默跳过等价于丢一条应答，发起方只会看到超时。
  Envelope bad;
  bad.type = MessageType::kForward;
  uvpp::tlv::Writer writer(&bad.body);
  writer.WriteBytes(uvpp::signaling::tags::kInner, "not-a-frame");
  auto failed = uvpp::signaling::ParseMessage(bad);
  CHECK_TRUE(!failed);
  CHECK_EQ(failed.error(), UV_EPROTO);

  // 内层是一整帧、后面还挂着垃圾：同样不接受（否则等于一条消息里放进了两帧）。
  std::string inner_wire;
  uvpp::signaling::EncodeFrame(envelope, &inner_wire);
  inner_wire.append("junk");
  Envelope trailing;
  trailing.type = MessageType::kForward;
  uvpp::tlv::Writer trailing_writer(&trailing.body);
  trailing_writer.WriteBytes(uvpp::signaling::tags::kInner, inner_wire);
  auto trailing_result = uvpp::signaling::ParseMessage(trailing);
  CHECK_TRUE(!trailing_result);
  CHECK_EQ(trailing_result.error(), UV_EPROTO);
}

// ---------------------------------------------------------------------------
// 3. `LocalRouter`：单节点的三种投递结果 + 节点名的构造期校验
// ---------------------------------------------------------------------------

struct LocalState {
  std::shared_ptr<Client> client;
  ClientId live;
  std::shared_ptr<LocalRouter> router;
  uvpp_test::Cell<int> connect{kPending};
  uvpp_test::Cell<int> sent{kPending};
  uvpp_test::Cell<int> queued{kPending};
  uvpp_test::Cell<int> not_online{kPending};
  uvpp_test::Cell<int> node_frame{kPending};
  uvpp_test::Cell<int> unknown_node{kPending};
};

Task<void> ProbeLocal(LocalState* state) {
  auto live = co_await state->router->Route(state->live, MakeProbeFrame(1, uvpp::signaling::flags::kReliable));
  state->sent = live ? static_cast<int>(*live) : live.error();

  const ClientId stranger = ClientId::FromUint64(0xABCDEF);
  auto queued = co_await state->router->Route(stranger, MakeProbeFrame(2, uvpp::signaling::flags::kReliable));
  state->queued = queued ? static_cast<int>(*queued) : queued.error();

  auto not_online = co_await state->router->Route(stranger, MakeProbeFrame(3, 0));
  state->not_online = not_online ? static_cast<int>(*not_online) : not_online.error();

  // 节点级帧：本节点没有处理器 → 投不出去（`kNotOnline`，不是错误）。
  auto node_frame = co_await state->router->RouteToNode(state->router->node(), MakeProbeFrame(4, 0));
  state->node_frame = node_frame ? static_cast<int>(*node_frame) : node_frame.error();

  // 单机部署里"别的节点"不是"暂时不在线"，是"这个部署里没有它"：`UV_ENOENT`。
  auto unknown = co_await state->router->RouteToNode("node-z", MakeProbeFrame(5, 0));
  state->unknown_node = unknown ? static_cast<int>(*unknown) : unknown.error();
}

UVPP_TEST(router, local_router_three_delivery_states) {
  LoopThread thread("uvpp.router.local");
  CHECK_EQ(thread.Start(), 0);

  // 空指针是部署错误（"路由到一个不存在的 Server"），构造期就该失败。
  uvpp_test::Cell<int> no_server{kPending};
  thread.RunInLoopSync([&]() {
    auto router = LocalRouter::Create(nullptr);
    no_server = router ? 0 : router.error();
  });
  CHECK_EQ(no_server.get(), UV_EINVAL);

  LocalState state;
  std::shared_ptr<Server> server;
  unsigned short port = 0;
  // `LocalRouter` 也是 `Service`：必须挂进链首，否则误投进来的 `forward` 会变成
  // "这个节点不支持 forward"（兄弟节点会把它当成链路异常）。链只能在 Create 时定下，
  // 而路由器又要拿 Server 的节点名——所以先建空链、把链交给 Server、再建路由器并 Add
  // （与 `StartClusterNode` 同一套顺序；注意路由器必须绑在**正在服务**的那个 Server 上）。
  uvpp_test::Cell<int> serving{kPending};
  thread.RunInLoopSync([&]() {
    auto chain = ServiceChain::Create({});
    if (!chain) {
      serving = chain.error();
      return;
    }
    ServerOptions options;
    options.bind = Endpoint::LoopbackIpv4(0);
    options.node = "node-a";
    options.heartbeat = 200ms;
    options.idle_timeout = 10s;
    ServerDependencies deps;
    deps.clients = std::make_shared<MemoryClientStore>();
    deps.routing = std::make_shared<MemoryRoutingStore>();
    deps.ids = std::make_shared<SnowflakeIds>(1);
    deps.auth = std::make_shared<TestAuth>();
    deps.service = *chain;
    auto created = Server::Create(thread.loop(), options, deps);
    if (!created) {
      serving = created.error();
      return;
    }
    server = *created;
    auto local = LocalRouter::Create(*created);
    if (!local) {
      serving = local.error();
      return;
    }
    state.router = *local;
    (*chain)->Add(state.router);
    port = server->local_endpoint().port();
    UVPP_GO(thread.loop(), server->Serve());
    serving = 0;
  });
  CHECK_EQ(serving.get(), 0);

  thread.RunInLoopSync([&]() {
    ClientOptions options;
    options.server = Endpoint::LoopbackIpv4(port);
    options.token = "good:x";
    options.device_hint = "x";
    options.request_timeout = 3s;
    auto created = Client::Create(thread.loop(), options);
    if (!created) {
      state.connect = created.error();
      return;
    }
    state.client = *created;
    UVPP_GO(thread.loop(), ConnectInto(state.client, &state.live, &state.connect));
  });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state.connect != kPending; }, 5s));
  CHECK_EQ(state.connect.get(), 0);

  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), ProbeLocal(&state)); });
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() {
        return state.sent != kPending && state.queued != kPending && state.not_online != kPending &&
               state.node_frame != kPending && state.unknown_node != kPending;
      },
      5s));

  CHECK_EQ(state.sent.get(), static_cast<int>(Server::Delivery::kSent));
  // 可靠消息对"本节点离线的人"是对的处置：进离线队列，等他回来。
  CHECK_EQ(state.queued.get(), static_cast<int>(Server::Delivery::kQueued));
  CHECK_EQ(state.not_online.get(), static_cast<int>(Server::Delivery::kNotOnline));
  CHECK_EQ(state.node_frame.get(), static_cast<int>(Server::Delivery::kNotOnline));
  CHECK_EQ(state.unknown_node.get(), UV_ENOENT);

  CloseClient(thread, state.client);
  thread.RunInLoopSync([&]() { server->Close(); });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 4. 集群夹具：两个节点、共享台账、双向链路
// ---------------------------------------------------------------------------

struct Cluster {
  std::shared_ptr<MemoryRoutingStore> routing;
  std::shared_ptr<Server> server[2];
  std::shared_ptr<ClusterRouter> router[2];
  std::shared_ptr<NegotiationService> negotiate[2];
  std::shared_ptr<Client> link_client[2];  // [0] → node-b，[1] → node-a
  std::shared_ptr<Client> peer_client[2];  // 真客户端：X 在 node-a，Y 在 node-b
  ClientId peer_id[2];
  unsigned short port[2]{};

  uvpp_test::Cell<int> connect[2];
  uvpp_test::Cell<int> linked[2];
};

const char* NodeName(int index) { return index == 0 ? "node-a" : "node-b"; }

/// 起一个节点：Server + ClusterRouter + NegotiationService。
///
/// 链的装配顺序是**先建空链、逐项 Add、再把链交给 Server**：路由器需要 Server 拿节点名，
/// 而 Server 需要链，这个顺序把"先有鸡还是先有蛋"绕开，同时保证 `forward` 排在链首
/// （顺序即优先级，见 `ServiceChain`）。
int StartClusterNode(LoopThread& thread, Cluster* cluster, int index) {
  int status = 0;
  thread.RunInLoopSync([&]() {
    NegotiationOptions negotiate_options;
    // 票据链路由 `negotiate.*` 的用例覆盖；这一组只证"跨节点投递 + 归属认领"。
    // `deps.tickets` 必须留空，否则 Precheck 仍会强校验票据（见它的条件）。
    negotiate_options.require_ticket = false;
    auto negotiate = NegotiationService::Create(NegotiationService::Deps{}, negotiate_options);
    if (!negotiate) {
      status = negotiate.error();
      return;
    }
    cluster->negotiate[index] = *negotiate;

    auto chain = ServiceChain::Create({});
    if (!chain) {
      status = chain.error();
      return;
    }

    ServerOptions options;
    options.bind = Endpoint::LoopbackIpv4(0);
    options.node = NodeName(index);
    options.heartbeat = 200ms;
    options.idle_timeout = 10s;
    ServerDependencies deps;
    deps.clients = std::make_shared<MemoryClientStore>();
    deps.routing = cluster->routing;
    deps.ids = std::make_shared<SnowflakeIds>(static_cast<std::uint16_t>(index + 1));
    deps.auth = std::make_shared<TestAuth>();
    deps.service = *chain;
    auto created = Server::Create(thread.loop(), options, deps);
    if (!created) {
      status = created.error();
      return;
    }
    cluster->server[index] = *created;

    ClusterOptions cluster_options;
    cluster_options.node = NodeName(index);
    cluster_options.routing = cluster->routing;
    auto router = ClusterRouter::Create(cluster_options, cluster->server[index]);
    if (!router) {
      status = router.error();
      return;
    }
    cluster->router[index] = *router;

    (*chain)->Add(cluster->router[index]);
    (*chain)->Add(cluster->negotiate[index]);

    cluster->negotiate[index]->AttachServer(cluster->server[index]);
    cluster->negotiate[index]->AttachRouter(cluster->router[index]);
    // 应答回到本节点时由它认领：判据是 `neg_id` 的归属前缀。
    cluster->router[index]->AddNodeHandler(cluster->negotiate[index]);

    cluster->port[index] = cluster->server[index]->local_endpoint().port();
    UVPP_GO(thread.loop(), cluster->server[index]->Serve());
  });
  return status;
}

std::shared_ptr<Client> MakeClusterClient(LoopThread& thread, unsigned short port, const char* user) {
  std::shared_ptr<Client> client;
  thread.RunInLoopSync([&]() {
    ClientOptions options;
    options.server = Endpoint::LoopbackIpv4(port);
    options.token = std::string("good:") + user;
    options.device_hint = user;
    options.request_timeout = 3s;
    auto created = Client::Create(thread.loop(), options);
    if (created) {
      client = *created;
    }
  });
  return client;
}

Task<void> ConnectPeer(Cluster* cluster, int index) {
  auto connected = co_await cluster->peer_client[index]->Connect();
  if (!connected) {
    cluster->connect[index] = connected.error();
    co_return;
  }
  cluster->peer_id[index] = cluster->peer_client[index]->client_id();
  cluster->connect[index] = 0;
}

/// 建一条到对端节点的链路并登记。必须先连上再 `AttachPeer`：`ClientPeerLink` 的节点名
/// 来自握手（`hello_ok.node`），没连上时它是空的，而空 key 的链路永远命中不了。
Task<void> LinkPeers(Cluster* cluster, int index) {
  auto connected = co_await cluster->link_client[index]->Connect();
  if (!connected) {
    cluster->linked[index] = connected.error();
    co_return;
  }
  auto link = ClientPeerLink::Create(cluster->link_client[index], NodeName(index == 0 ? 1 : 0));
  if (!link) {
    cluster->linked[index] = link.error();
    co_return;
  }
  cluster->router[index]->AttachPeer(*link);
  cluster->linked[index] = 0;
}

bool BringUp(LoopThread& thread, Cluster* cluster) {
  cluster->connect[0] = kPending;
  cluster->connect[1] = kPending;
  cluster->linked[0] = kPending;
  cluster->linked[1] = kPending;
  cluster->routing = std::make_shared<MemoryRoutingStore>();
  if (StartClusterNode(thread, cluster, 0) != 0 || StartClusterNode(thread, cluster, 1) != 0) {
    return false;
  }
  cluster->peer_client[0] = MakeClusterClient(thread, cluster->port[0], "x");
  cluster->peer_client[1] = MakeClusterClient(thread, cluster->port[1], "y");
  cluster->link_client[0] = MakeClusterClient(thread, cluster->port[1], "link-a");
  cluster->link_client[1] = MakeClusterClient(thread, cluster->port[0], "link-b");
  if (!cluster->peer_client[0] || !cluster->peer_client[1] || !cluster->link_client[0] ||
      !cluster->link_client[1]) {
    return false;
  }
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), ConnectPeer(cluster, 0));
    UVPP_GO(thread.loop(), ConnectPeer(cluster, 1));
    UVPP_GO(thread.loop(), LinkPeers(cluster, 0));
    UVPP_GO(thread.loop(), LinkPeers(cluster, 1));
  });
  return uvpp_test::WaitFor(
      [&]() {
        return cluster->connect[0] != kPending && cluster->connect[1] != kPending &&
               cluster->linked[0] != kPending && cluster->linked[1] != kPending;
      },
      10s);
}

void TearDown(LoopThread& thread, Cluster* cluster) {
  for (int i = 0; i < 2; ++i) {
    CloseClient(thread, cluster->peer_client[i]);
    CloseClient(thread, cluster->link_client[i]);
  }
  thread.RunInLoopSync([&]() {
    for (int i = 0; i < 2; ++i) {
      if (cluster->server[i]) {
        cluster->server[i]->Close();
      }
    }
  });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 5. 跨节点投递：一帧从 A 投到挂在 B 上的客户端
// ---------------------------------------------------------------------------

struct ForwardState {
  std::shared_ptr<Client> target;  // Y（在 node-b）
  std::shared_ptr<Client> source;  // X（在 node-a）
  std::shared_ptr<ClusterRouter> router;
  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Cell<int> unknown{kPending};
  uvpp_test::Cell<int> received{kPending};
  uvpp_test::Cell<unsigned> body_ok{0};
};

Task<void> DeliverAcross(ForwardState* state) {
  auto sent = co_await state->router->Route(state->target->client_id(),
                                            MakeProbeFrame(7, uvpp::signaling::flags::kReliable));
  state->status = sent ? static_cast<int>(*sent) : sent.error();

  // 谁都不认识的人：不可靠消息就是"投不出去"（可靠消息会落到本节点离线队列，见上一条用例）。
  auto unknown = co_await state->router->Route(ClientId::FromUint64(0x5150), MakeProbeFrame(8, 0));
  state->unknown = unknown ? static_cast<int>(*unknown) : unknown.error();
}

Task<void> ReceiveOnce(ForwardState* state) {
  uvpp::Deadline deadline(uvpp::Loop::Current(), 5s);
  auto envelope = co_await state->target->Receive(deadline.Token());
  if (!envelope) {
    state->received = envelope.error();
    co_return;
  }
  state->received = 0;
  auto parsed = uvpp::signaling::ParseMessage(*envelope);
  if (!parsed) {
    state->received = -1;
    co_return;
  }
  auto* notify = std::get_if<Notify>(&*parsed);
  if (notify != nullptr && notify->seq == 7 && notify->block_id == 1) {
    state->body_ok = 1;
  }
}

UVPP_TEST(router, cluster_routes_to_peer_node) {
  LoopThread thread("uvpp.router.cluster");
  CHECK_EQ(thread.Start(), 0);

  Cluster cluster;
  CHECK_TRUE(BringUp(thread, &cluster));
  CHECK_EQ(cluster.connect[0].get(), 0);
  CHECK_EQ(cluster.connect[1].get(), 0);
  CHECK_EQ(cluster.linked[0].get(), 0);
  CHECK_EQ(cluster.linked[1].get(), 0);

  uvpp_test::Cell<long> peers{kPending};
  thread.RunInLoopSync([&]() { peers = static_cast<long>(cluster.router[0]->peer_count()); });
  CHECK_EQ(peers.get(), 1L);

  ForwardState state;
  state.target = cluster.peer_client[1];
  state.source = cluster.peer_client[0];
  state.router = cluster.router[0];
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), ReceiveOnce(&state));
    UVPP_GO(thread.loop(), DeliverAcross(&state));
  });
  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return state.status != kPending && state.unknown != kPending; }, 5s));
  CHECK_EQ(state.status.get(), static_cast<int>(Server::Delivery::kSent));
  CHECK_EQ(state.unknown.get(), static_cast<int>(Server::Delivery::kNotOnline));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return state.received != kPending; }, 5s));
  CHECK_EQ(state.received.get(), 0);
  // 内层帧的头与体都要原样过去：转发不改写 `request_id`、不动体。
  CHECK_EQ(state.body_ok.get(), 1u);

  // 链路质量与 Prometheus 导出：node + peer 两个标签，一条链路一条样本。
  RouterStats stats;
  std::vector<LinkQuality> links;
  thread.RunInLoopSync([&]() {
    stats = cluster.router[0]->stats();
    links = cluster.router[0]->links();
  });
  CHECK_EQ(stats.remote, static_cast<std::uint64_t>(1));
  CHECK_EQ(stats.inbound, static_cast<std::uint64_t>(0));
  CHECK_EQ(links.size(), static_cast<std::size_t>(1));
  if (!links.empty()) {
    CHECK_TRUE(links[0].node == "node-a");
    CHECK_TRUE(links[0].peer == "node-b");
    CHECK_EQ(links[0].frames, static_cast<std::uint64_t>(1));
    CHECK_EQ(links[0].failures, static_cast<std::uint64_t>(0));
    CHECK_EQ(links[0].loss_ppm, 0u);
  }

  NodeSnapshot snapshot;
  snapshot.node = "node-a";
  snapshot.links = links;
  auto body = PackSnapshot(snapshot);
  CHECK_TRUE(body);
  if (body) {
    auto reparsed = ParseSnapshot(*body);
    CHECK_TRUE(reparsed);
    if (reparsed) {
      CHECK_EQ(reparsed->links.size(), links.size());
      if (!reparsed->links.empty()) {
        CHECK_TRUE(reparsed->links[0].peer == "node-b");
        CHECK_EQ(reparsed->links[0].frames, static_cast<std::uint64_t>(1));
      }
      const std::string text = ToPrometheus(*reparsed);
      CHECK_TRUE(text.find("uvpp_link_rtt_seconds{node=\"node-a\",peer=\"node-b\"}") !=
                 std::string::npos);
      CHECK_TRUE(text.find("uvpp_link_frames_total{node=\"node-a\",peer=\"node-b\"} 1") !=
                 std::string::npos);
      CHECK_TRUE(text.find("uvpp_link_loss_ratio{node=\"node-a\",peer=\"node-b\"} 0.000") !=
                 std::string::npos);
      // 单机快照里不出现链路样本（v3.34 的 26 条样本一条不多）。
      NodeSnapshot solo;
      solo.node = "node-a";
      CHECK_TRUE(ToPrometheus(solo).find("uvpp_link_") == std::string::npos);
    }
  }

  TearDown(thread, &cluster);
}

// ---------------------------------------------------------------------------
// 6. 跨节点协商：发起方在 A、对端在 B，应答必须回到 A 的挂起项上
// ---------------------------------------------------------------------------

struct CrossState {
  std::shared_ptr<NegotiationClient> initiator;  // X（node-a 侧）
  std::shared_ptr<NegotiationClient> answerer;   // Y（node-b 侧）
  std::shared_ptr<Client> responder;

  uvpp_test::Cell<int> answered{kPending};
  uvpp_test::Cell<int> negotiated{kPending};
  uvpp_test::Cell<unsigned> status_ok{0};
  uvpp_test::Cell<unsigned> body_ok{0};
  uvpp_test::Cell<unsigned> owner_prefix{0};
  uvpp_test::Text seen_neg_id;
};

Task<void> AnswerAcross(CrossState* state) {
  uvpp::Deadline deadline(uvpp::Loop::Current(), 5s);
  auto envelope = co_await state->responder->Receive(deadline.Token());
  if (!envelope) {
    state->answered = envelope.error();
    co_return;
  }
  auto parsed = uvpp::signaling::ParseMessage(*envelope);
  if (!parsed) {
    state->answered = -1;
    co_return;
  }
  auto* negotiate = std::get_if<Negotiate>(&*parsed);
  if (negotiate == nullptr) {
    state->answered = -2;
    co_return;
  }
  // 跨节点转发过来的协商：`neg_id` 必须带发起方节点的归属前缀（应答靠它回家）。
  state->seen_neg_id.assign(negotiate->neg_id.c_str(), negotiate->neg_id.size());
  state->owner_prefix = NegIdOwnedBy(negotiate->neg_id, "node-a") ? 1 : 0;

  NegotiateAnswer answer;
  answer.p2p_session_id = negotiate->p2p_session_id;
  answer.neg_id = negotiate->neg_id;
  answer.status = Status::kOk;
  answer.body = "answer-from-node-b";
  auto sent = state->answerer->Respond(answer);
  state->answered = sent ? 0 : sent.error();
}

Task<void> NegotiateAcross(CrossState* state) {
  Negotiate request;
  request.p2p_session_id = "0123456789abcdef";
  request.peer = state->responder->client_id();
  request.file_id = "https://cdn.example.com/a.mp4";
  request.block_id = 3;
  request.body = "hello-from-node-a";
  auto reply = co_await state->initiator->Negotiate(request);
  if (!reply) {
    state->negotiated = reply.error();
    co_return;
  }
  state->negotiated = 0;
  state->status_ok = reply->status == Status::kOk ? 1 : 0;
  state->body_ok = reply->body == "answer-from-node-b" ? 1 : 0;
}

UVPP_TEST(router, cross_node_negotiation_returns_answer) {
  LoopThread thread("uvpp.router.negotiate");
  CHECK_EQ(thread.Start(), 0);

  Cluster cluster;
  CHECK_TRUE(BringUp(thread, &cluster));
  CHECK_EQ(cluster.connect[0].get(), 0);
  CHECK_EQ(cluster.connect[1].get(), 0);
  CHECK_EQ(cluster.linked[0].get(), 0);
  CHECK_EQ(cluster.linked[1].get(), 0);

  CrossState state;
  state.responder = cluster.peer_client[1];
  uvpp_test::Cell<int> armed{kPending};
  thread.RunInLoopSync([&]() {
    auto initiator = NegotiationClient::Create(cluster.peer_client[0]);
    if (!initiator) {
      armed = initiator.error();
      return;
    }
    state.initiator = *initiator;
    auto answerer = NegotiationClient::Create(cluster.peer_client[1]);
    if (!answerer) {
      armed = answerer.error();
      return;
    }
    state.answerer = *answerer;
    UVPP_GO(thread.loop(), AnswerAcross(&state));
    UVPP_GO(thread.loop(), NegotiateAcross(&state));
    armed = 0;
  });
  CHECK_EQ(armed.get(), 0);

  CHECK_TRUE(uvpp_test::WaitFor(
      [&]() { return state.answered != kPending && state.negotiated != kPending; }, 10s));
  // 这条断言本身就是"跨节点"的证据：单节点时接收方看不到带归属的 `neg_id`。
  CHECK_EQ(state.answered.get(), 0);
  CHECK_EQ(state.owner_prefix.get(), 1u);
  CHECK_TRUE(state.seen_neg_id.str().rfind("node-a/", 0) == 0);
  CHECK_EQ(state.negotiated.get(), 0);
  CHECK_EQ(state.status_ok.get(), 1u);
  CHECK_EQ(state.body_ok.get(), 1u);

  // 转发记账：A 发出协商（remote）、又收到应答（inbound/node_frames）；B 收到协商
  // （inbound）、把应答送回 A（remote）。四处都非零才说明整条环路真的通了。
  RouterStats stats[2];
  NegotiationStats negotiate_stats[2];
  thread.RunInLoopSync([&]() {
    for (int i = 0; i < 2; ++i) {
      stats[i] = cluster.router[i]->stats();
      negotiate_stats[i] = cluster.negotiate[i]->stats();
    }
  });
  CHECK_TRUE(stats[0].remote >= 1);
  CHECK_TRUE(stats[0].inbound >= 1);
  CHECK_TRUE(stats[0].node_frames >= 1);
  CHECK_TRUE(stats[1].inbound >= 1);
  CHECK_TRUE(stats[1].remote >= 1);
  CHECK_TRUE(negotiate_stats[0].answered >= 1);
  CHECK_TRUE(negotiate_stats[1].forwarded >= 1);
  CHECK_EQ(negotiate_stats[0].stale_answers, static_cast<std::uint64_t>(0));

  TearDown(thread, &cluster);
}

// ---------------------------------------------------------------------------
// 7. 构造期校验：节点名进 `neg_id` 的归属前缀，所以不能有分隔符
// ---------------------------------------------------------------------------

UVPP_TEST(router, server_rejects_node_names_with_separator) {
  LoopThread thread("uvpp.router.node-name");
  CHECK_EQ(thread.Start(), 0);

  uvpp_test::Cell<int> bad{kPending};
  uvpp_test::Cell<int> blank{kPending};
  uvpp_test::Cell<int> good{kPending};
  uvpp_test::Cell<int> unnamed{kPending};
  uvpp_test::Cell<unsigned> unnamed_named{0};
  uvpp_test::Text good_node;

  thread.RunInLoopSync([&]() {
    ServerDependencies deps;
    deps.clients = std::make_shared<MemoryClientStore>();
    deps.routing = std::make_shared<MemoryRoutingStore>();
    deps.ids = std::make_shared<SnowflakeIds>(1);
    deps.auth = std::make_shared<TestAuth>();

    ServerOptions options;
    options.bind = Endpoint::LoopbackIpv4(0);
    options.node = "node/a";
    auto with_slash = Server::Create(thread.loop(), options, deps);
    bad = with_slash ? 0 : with_slash.error();

    options.node = "node a";  // 空白同样会把认领变成猜谜（日志里也读不出边界）
    auto with_blank = Server::Create(thread.loop(), options, deps);
    blank = with_blank ? 0 : with_blank.error();

    options.node = "node-a.1:5060";
    auto valid = Server::Create(thread.loop(), options, deps);
    if (!valid) {
      good = valid.error();
    } else {
      good = 0;
      good_node.assign((*valid)->node().c_str(), (*valid)->node().size());
      (*valid)->Close();
    }

    // 空名字：构造期填成 `bind`，所以 `node()` 永远非空（`neg_id` 前缀不会空转）。
    ServerOptions defaulted;
    defaulted.bind = Endpoint::LoopbackIpv4(0);
    auto filled = Server::Create(thread.loop(), defaulted, deps);
    if (!filled) {
      unnamed = filled.error();
    } else {
      unnamed = 0;
      unnamed_named = (*filled)->node().empty() ? 0 : 1;
      (*filled)->Close();
    }
  });

  CHECK_EQ(bad.get(), UV_EINVAL);
  CHECK_EQ(blank.get(), UV_EINVAL);
  CHECK_EQ(good.get(), 0);
  CHECK_TRUE(good_node.str() == "node-a.1:5060");
  CHECK_EQ(unnamed.get(), 0);
  CHECK_EQ(unnamed_named.get(), 1u);

  thread.Stop();
  thread.Join();
}

}  // namespace
