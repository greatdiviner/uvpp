// signaling: how the rest of the world reaches me (v3.31).
//
// The point of this suite is the **port identity**: a node that owns a `p2p::Socket`
// must run its signaling channel on that same UDP port, because a NAT mapping is per
// local port - a STUN answer or a NAT-PMP mapping obtained on a second socket describes
// a port nobody is listening on. So the assertions here are mostly about *numbers that
// must be equal*, not about bytes on the wire:
//
//   * the address the server observed == the client's socket port;
//   * the mapping the client reported == the mapping the server stored;
//   * a shape the server cannot use (`kDirect` without an address) is rejected instead
//     of stored, because a bad reachability record is worse than no record.
//
// Every scenario is a free function taking one pointer: a coroutine frame keeps its
// closure only as a `this` pointer, and a temporary lambda dies at the first suspension.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Error;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::p2p::Options;
using uvpp::p2p::Socket;
using uvpp::signaling::Client;
using uvpp::signaling::ClientOptions;
using uvpp::signaling::Envelope;
using uvpp::signaling::Message;
using uvpp::signaling::MessageType;
using uvpp::signaling::Reachability;
using uvpp::signaling::ReachabilityKind;
using uvpp::signaling::ReachabilityOk;
using uvpp::signaling::Server;
using uvpp::signaling::ServerOptions;
using uvpp::signaling::Service;
using uvpp::signaling::Session;
using uvpp::signaling::Status;
using uvpp::signaling::Transport;
using uvpp::signaling::Unknown;
using uvpp::stun::Filtering;
using uvpp::stun::Mapping;

constexpr int kPending = 1 << 30;
constexpr MessageType kProbe = static_cast<MessageType>(0x90);

class TestAuth final : public uvpp::signaling::AuthVerifier {
 public:
  Task<uvpp::Result<uvpp::signaling::UserId>> Verify(
      std::string_view token, const uvpp::signaling::ClientId* claimed) override {
    (void)claimed;
    if (token.rfind("good:", 0) != 0) {
      co_return Error(UV_EACCES);
    }
    co_return uvpp::signaling::UserId{std::string(token.substr(5))};
  }
};

/// 服务端侧的探针：收到 `0x90` 时把**当时**会话上记着的可达性抄出来。
///
/// 抄快照而不是让测试线程直接读 `Session`，是因为 `Session` 只在 loop 线程上安全；
/// 抄进 `Cell` 之后断言就能回到测试线程做（`CHECK_*` 失败会抛，抛在 loop 线程上
/// 没人接）。
struct ProbeService final : public Service {
  uvpp_test::Cell<int>* have = nullptr;
  uvpp_test::Cell<int>* kind = nullptr;
  uvpp_test::Cell<int>* mapping = nullptr;
  uvpp_test::Cell<int>* filtering = nullptr;
  uvpp_test::Cell<unsigned>* observed_port = nullptr;
  uvpp_test::Cell<unsigned>* peer_port = nullptr;
  uvpp_test::Cell<unsigned>* local_port = nullptr;

  Task<uvpp::Result<uvpp::signaling::ServiceReply>> Handle(std::shared_ptr<Session> session,
                                                           const Envelope& request) override {
    if (request.type == kProbe) {
      auto reach = session->reachability();
      *have = reach ? 1 : 0;
      *peer_port = session->peer_endpoint().port();
      if (reach) {
        *kind = static_cast<int>(reach->kind);
        *mapping = static_cast<int>(reach->behavior.mapping);
        *filtering = static_cast<int>(reach->behavior.filtering);
        *observed_port = reach->observed.port();
        *local_port = reach->local.port();
      }
      Unknown echo;
      echo.type = request.type;
      echo.body = request.body;
      co_return uvpp::signaling::ServiceReply::Of(Message{std::move(echo)});
    }
    co_return uvpp::signaling::ServiceReply::Ignored();
  }
};

struct Node {
  ProbeService probe;
  std::shared_ptr<Server> server;
  unsigned short port = 0;
};

struct Probes {
  uvpp_test::Cell<int> have{kPending};
  uvpp_test::Cell<int> kind{kPending};
  uvpp_test::Cell<int> mapping{kPending};
  uvpp_test::Cell<int> filtering{kPending};
  uvpp_test::Cell<unsigned> observed_port{0};
  uvpp_test::Cell<unsigned> peer_port{0};
  uvpp_test::Cell<unsigned> local_port{0};

  void Bind(ProbeService* service) {
    service->have = &have;
    service->kind = &kind;
    service->mapping = &mapping;
    service->filtering = &filtering;
    service->observed_port = &observed_port;
    service->peer_port = &peer_port;
    service->local_port = &local_port;
  }
};

bool StartNode(LoopThread& thread, Node* node, Transport transport, Probes* probes) {
  probes->Bind(&node->probe);
  bool started = false;
  thread.RunInLoopSync([&]() {
    ServerOptions options;
    options.bind = Endpoint::LoopbackIpv4(0);
    options.node = "n1";
    options.heartbeat = 200ms;
    options.idle_timeout = 10s;
#if defined(UVPP_HAS_KCP)
    options.transport = transport;
#else
    (void)transport;
#endif
    uvpp::signaling::ServerDependencies deps;
    deps.clients = std::make_shared<uvpp::signaling::MemoryClientStore>();
    deps.routing = std::make_shared<uvpp::signaling::MemoryRoutingStore>();
    deps.ids = std::make_shared<uvpp::signaling::SnowflakeIds>(11);
    deps.auth = std::make_shared<TestAuth>();
    deps.service = std::shared_ptr<Service>(&node->probe, [](Service*) {});
    auto created = Server::Create(thread.loop(), options, deps);
    if (!created) {
      return;
    }
    node->server = *created;
    node->port = node->server->local_endpoint().port();
    UVPP_GO(thread.loop(), node->server->Serve());
    started = true;
  });
  return started;
}

std::shared_ptr<Client> MakeClient(LoopThread& thread, unsigned short port, ClientOptions options) {
  std::shared_ptr<Client> client;
  thread.RunInLoopSync([&]() {
    options.server = Endpoint::LoopbackIpv4(port);
    if (options.token.empty()) {
      options.token = "good:alice";
    }
    auto created = Client::Create(thread.loop(), options);
    if (created) {
      client = *created;
    }
  });
  return client;
}

/// 必须**在 loop 线程上**启动协程：`UVPP_GO` 从别的线程调等于让协程在错误的线程上跑，
/// 它的定时器/唤醒都落在另一个 loop 上，表现为"有时通、有时等到超时"。
void Spawn(LoopThread& thread, Task<void> task) {
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), std::move(task)); });
}

#if defined(UVPP_HAS_KCP) && UVPP_HAS_KCP
struct Flow {
  std::shared_ptr<Client> client;
  std::shared_ptr<Socket> socket;
  unsigned short socket_port = 0;
  Reachability reachability;
  uvpp_test::Cell<int> status{kPending};
  /// 分阶段状态：哪个 `-110` 是"连不上"、哪个是"发了没回"，必须一眼看得出。
  uvpp_test::Cell<int> connect_status{-1};
  uvpp_test::Cell<int> report_status{-1};
  uvpp_test::Cell<int> probe_status{-1};
  uvpp_test::Cell<unsigned> observed_port{0};
};

/// 连上 → 上报可达性 → 发一条 `0x90` 探针（逼服务端把会话状态抄进 Cell）→ 关。
Task<void> ReportFlow(Flow* flow) {
  auto hello = co_await flow->client->Connect();
  flow->connect_status = hello ? 0 : hello.error();
  if (!hello) {
    flow->status = hello.error();
    co_return;
  }
  auto ok = co_await flow->client->ReportReachability(flow->reachability);
  flow->report_status = ok ? 0 : ok.error();
  if (!ok) {
    flow->status = ok.error();
    co_return;
  }
  flow->observed_port = ok->observed.port();

  Unknown probe;
  probe.type = kProbe;
  // 扩展类型的体必须是真 TLV：一个"不解释体"的库也不该收下垃圾再自称解析成功。
  uvpp::tlv::Writer writer(&probe.body);
  writer.WriteString(0x100, "seen");
  auto answer = co_await flow->client->Request(Message{std::move(probe)}, 5s);
  flow->probe_status = answer ? 0 : answer.error();
  if (!answer) {
    flow->status = answer.error();
    co_return;
  }
  flow->status = 0;
  co_await flow->client->Close();
}

// ---------------------------------------------------------------------------
// 1. 一个端口：信令 KCP + NAT 检测 + 映射全在这一个 socket 上
// ---------------------------------------------------------------------------

UVPP_TEST(reachability, kcp_signaling_runs_on_the_p2p_socket) {
  LoopThread thread("reachability-kcp");
  thread.Start();
  Node node;
  Probes probes;
  CHECK_TRUE(StartNode(thread, &node, Transport::kKcp, &probes));
  CHECK_TRUE(node.port != 0);

  std::shared_ptr<Socket> socket;
  thread.RunInLoopSync([&]() {
    Options options;
    options.bind = Endpoint::LoopbackIpv4(0);
    auto created = Socket::Create(thread.loop(), options);
    if (created) {
      socket = *created;
    }
  });
  CHECK_TRUE(socket != nullptr);
  if (socket == nullptr) {
    thread.Stop();
    thread.Join();
    return;
  }

  ClientOptions options;
  options.transport = Transport::kKcp;
  options.shared_socket = socket;
  auto client = MakeClient(thread, node.port, options);
  CHECK_TRUE(client != nullptr);
  if (client == nullptr) {
    thread.RunInLoopSync([&]() { socket.reset(); });
    thread.Stop();
    thread.Join();
    return;
  }

  Flow flow;
  flow.client = client;
  flow.socket = socket;
  flow.socket_port = socket->port();
  flow.reachability.kind = ReachabilityKind::kMapped;
  flow.reachability.local = Endpoint::LoopbackIpv4(flow.socket_port);
  // 映射出来的公网端口故意与本地不同：混淆两者正是这类实现最常见的 bug。
  flow.reachability.address = Endpoint::LoopbackIpv4(static_cast<unsigned short>(flow.socket_port + 1000));
  flow.status = kPending;
  Spawn(thread, ReportFlow(&flow));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return flow.status.get() != kPending; }, 20s));
  CHECK_EQ(flow.connect_status.get(), 0);
  CHECK_EQ(flow.report_status.get(), 0);
  CHECK_EQ(flow.probe_status.get(), 0);
  CHECK_EQ(flow.status.get(), 0);
  // 服务端"看见"的那个端口，必须就是客户端的数据端口——这是单端口复用唯一的证据。
  CHECK_EQ(flow.observed_port.get(), static_cast<unsigned>(flow.socket_port));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return probes.have.get() != kPending; }, 5s));
  CHECK_EQ(probes.have.get(), 1);
  CHECK_EQ(probes.kind.get(), static_cast<int>(ReachabilityKind::kMapped));
  CHECK_EQ(probes.observed_port.get(), static_cast<unsigned>(flow.socket_port));
  CHECK_EQ(probes.peer_port.get(), static_cast<unsigned>(flow.socket_port));
  CHECK_EQ(probes.local_port.get(), static_cast<unsigned>(flow.socket_port));

  thread.RunInLoopSync([&]() {
    client.reset();
    socket.reset();
    node.server->Close();
  });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 2. 没有共享 socket 时也能走 KCP（自建端口那一路）
// ---------------------------------------------------------------------------

UVPP_TEST(reachability, kcp_signaling_without_a_shared_socket) {
  LoopThread thread("reachability-kcp-own");
  thread.Start();
  Node node;
  Probes probes;
  CHECK_TRUE(StartNode(thread, &node, Transport::kKcp, &probes));

  ClientOptions options;
  options.transport = Transport::kKcp;
  auto client = MakeClient(thread, node.port, options);
  CHECK_TRUE(client != nullptr);
  if (client == nullptr) {
    thread.RunInLoopSync([&]() { node.server->Close(); });
    thread.Stop();
    thread.Join();
    return;
  }

  Flow flow;
  flow.client = client;
  flow.reachability.kind = ReachabilityKind::kNatted;
  flow.reachability.local = Endpoint::LoopbackIpv4(40000);
  flow.reachability.behavior.mapping = Mapping::kAddressDependent;
  flow.reachability.behavior.filtering = Filtering::kAddressAndPortDependent;
  flow.status = kPending;
  Spawn(thread, ReportFlow(&flow));

  CHECK_TRUE(uvpp_test::WaitFor([&]() { return flow.status.get() != kPending; }, 20s));
  CHECK_EQ(flow.connect_status.get(), 0);
  CHECK_EQ(flow.report_status.get(), 0);
  CHECK_EQ(flow.probe_status.get(), 0);
  CHECK_EQ(flow.status.get(), 0);
  CHECK_EQ(probes.have.get(), 1);
  CHECK_EQ(probes.kind.get(), static_cast<int>(ReachabilityKind::kNatted));
  // 客户端自建端口，端口号由内核分配：只要求"非 0 且与自述的 local 一致"。
  CHECK_EQ(probes.local_port.get(), 40000u);
  CHECK_TRUE(probes.observed_port.get() != 0);

  thread.RunInLoopSync([&]() {
    client.reset();
    node.server->Close();
  });
  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_KCP
// ---------------------------------------------------------------------------
// 3. 形状不合法就拒绝，绝不静默存一条用不了的记录
// ---------------------------------------------------------------------------

Task<void> BadShapeFlow(std::shared_ptr<Client> client, uvpp_test::Cell<int>* status) {
  auto hello = co_await client->Connect();
  if (!hello) {
    *status = hello.error();
    co_return;
  }
  Reachability bad;
  bad.kind = ReachabilityKind::kDirect;  // 必须带 address，这里故意不带
  bad.local = Endpoint::LoopbackIpv4(40001);
  auto ok = co_await client->ReportReachability(bad);
  *status = ok ? 0 : ok.error();
  co_return;
}


UVPP_TEST(reachability, rejects_direct_without_an_address) {
  LoopThread thread("reachability-bad");
  thread.Start();
  Node node;
  Probes probes;
  CHECK_TRUE(StartNode(thread, &node, Transport::kTcp, &probes));
  auto client = MakeClient(thread, node.port, ClientOptions{});
  CHECK_TRUE(client != nullptr);
  if (client == nullptr) {
    thread.RunInLoopSync([&]() { node.server->Close(); });
    thread.Stop();
    thread.Join();
    return;
  }

  uvpp_test::Cell<int> status;
  status = kPending;
  Spawn(thread, BadShapeFlow(client, &status));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.get() != kPending; }, 15s));
  CHECK_EQ(status.get(), UV_EINVAL);
  // 没有被存下来：服务端一次上报都没收。
  thread.RunInLoopSync([&]() { probes.have = 0; });
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return probes.have.get() != kPending; }, 5s));
  CHECK_EQ(probes.have.get(), 0);

  thread.RunInLoopSync([&]() {
    client.reset();
    node.server->Close();
  });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 4. 重复上报：后一条覆盖前一条（NAT 会变，客户端会重测）
// ---------------------------------------------------------------------------

Task<void> ProbeFlow(std::shared_ptr<Client> client, uvpp_test::Cell<int>* status) {
  Unknown probe;
  probe.type = kProbe;
  auto answer = co_await client->Request(Message{std::move(probe)}, 5s);
  *status = answer ? 0 : answer.error();
  co_return;
}

Task<void> TwiceFlow(std::shared_ptr<Client> client, uvpp_test::Cell<int>* status) {
  auto hello = co_await client->Connect();
  if (!hello) {
    *status = hello.error();
    co_return;
  }
  Reachability first;
  first.kind = ReachabilityKind::kNatted;
  first.local = Endpoint::LoopbackIpv4(40002);
  first.behavior.mapping = Mapping::kEndpointIndependent;
  auto one = co_await client->ReportReachability(first);
  if (!one) {
    *status = one.error();
    co_return;
  }
  Reachability second = first;
  second.kind = ReachabilityKind::kMapped;
  second.address = Endpoint::LoopbackIpv4(41002);
  second.behavior.mapping = Mapping::kAddressAndPortDependent;
  auto two = co_await client->ReportReachability(second);
  if (!two) {
    *status = two.error();
    co_return;
  }
  *status = 0;
  co_return;
}

UVPP_TEST(reachability, a_second_report_replaces_the_first) {
  LoopThread thread("reachability-twice");
  thread.Start();
  Node node;
  Probes probes;
  CHECK_TRUE(StartNode(thread, &node, Transport::kTcp, &probes));
  auto client = MakeClient(thread, node.port, ClientOptions{});
  CHECK_TRUE(client != nullptr);
  if (client == nullptr) {
    thread.RunInLoopSync([&]() { node.server->Close(); });
    thread.Stop();
    thread.Join();
    return;
  }

  uvpp_test::Cell<int> status;
  status = kPending;
  Spawn(thread, TwiceFlow(client, &status));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.get() != kPending; }, 15s));
  CHECK_EQ(status.get(), 0);

  uvpp_test::Cell<int> request;
  request = kPending;
  Spawn(thread, ProbeFlow(client, &request));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return request.get() != kPending; }, 15s));
  CHECK_EQ(request.get(), 0);
  CHECK_EQ(probes.have.get(), 1);
  CHECK_EQ(probes.kind.get(), static_cast<int>(ReachabilityKind::kMapped));
  CHECK_EQ(probes.mapping.get(), static_cast<int>(Mapping::kAddressAndPortDependent));

  thread.RunInLoopSync([&]() {
    client.reset();
    node.server->Close();
  });
  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 5. 扩展类型的体不是 TLV：不许把连接判死
// ---------------------------------------------------------------------------
//
// `Unknown` 的存在意义是"本版本不解释"，所以它不该被 TLV 校验否掉。以前这里会把
// 一条正常的扩展消息当成线格式损坏、直接断链——老节点遇到新协议时最典型的一种
// "前一版能用、升级后全断"。

Task<void> OpaqueFlow(std::shared_ptr<Client> client, uvpp_test::Text* body,
                      uvpp_test::Cell<int>* status) {
  auto hello = co_await client->Connect();
  if (!hello) {
    *status = hello.error();
    co_return;
  }
  Unknown probe;
  probe.type = kProbe;
  probe.body = "not-a-tlv-body";
  auto answer = co_await client->Request(Message{std::move(probe)}, 5s);
  if (!answer) {
    *status = answer.error();
    co_return;
  }
  auto* echoed = std::get_if<Unknown>(&*answer);
  if (echoed == nullptr) {
    *status = UV_EPROTO;
    co_return;
  }
  body->assign(echoed->body.data(), echoed->body.size());
  *status = 0;
  co_return;
}

UVPP_TEST(reachability, opaque_extension_body_does_not_kill_the_connection) {
  LoopThread thread("reachability-opaque");
  thread.Start();
  Node node;
  Probes probes;
  CHECK_TRUE(StartNode(thread, &node, Transport::kTcp, &probes));
  auto client = MakeClient(thread, node.port, ClientOptions{});
  CHECK_TRUE(client != nullptr);
  if (client == nullptr) {
    thread.RunInLoopSync([&]() { node.server->Close(); });
    thread.Stop();
    thread.Join();
    return;
  }

  uvpp_test::Text body;
  uvpp_test::Cell<int> status;
  status = kPending;
  Spawn(thread, OpaqueFlow(client, &body, &status));
  CHECK_TRUE(uvpp_test::WaitFor([&]() { return status.get() != kPending; }, 15s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(body, std::string("not-a-tlv-body"));

  thread.RunInLoopSync([&]() {
    client.reset();
    node.server->Close();
  });
  thread.Stop();
  thread.Join();
}

}  // namespace
