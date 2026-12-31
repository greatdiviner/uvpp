// signaling: P2P negotiation + policy (v3.33).
//
// What this suite pins down, and why each one is worth a test:
//
//   * **预校验在转发之前**：一张用过的票、一个被阻断的对端，必须当场被拒——否则被
//     骚扰的是无辜的节点（对端收到一条它无法处理的协商）。
//   * **结论可能十秒后才到**：代答必须带上发起方那条请求的 `request_id`，否则
//     `Request()` 只会看到"超时"，而真正的原因（对端拒绝/打洞失败）丢在半路上。
//   * **超时是一条正常路径**：没有它，打洞失败会让发起方挂到天荒地老。
//   * **兜底必须有地址**：`kRelay`/`kOrigin` 却不带地址是"看起来有救、实际连不上"，
//     编解码层就该拒（这一条在消息往返用例里）。
//
// 场景都写成"自由函数 + State 指针"：协程帧只保存 `this`，临时 lambda 在第一次挂起
// 之后就是 UAF（tests/test_signaling_reachability.cc 顶部有同一个坑的记录）。
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include <uvpp/core/tlv.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

// 票据签名是密码学操作，只在 UVPP_FILTER_CRYPTO=ON（UVPP_HAS_FILTER_CRYPTO）时编译；
// 缺少加密时这一组用例整体跳过，文件本身仍参与编译。
#if UVPP_HAS_FILTER_CRYPTO


using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Error;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::signaling::CatalogClient;
using uvpp::signaling::CatalogService;
using uvpp::signaling::Client;
using uvpp::signaling::ClientId;
using uvpp::signaling::ClientOptions;
using uvpp::signaling::FallbackKind;
using uvpp::signaling::HmacTicketSigner;
using uvpp::signaling::MemoryCatalogStore;
using uvpp::signaling::MemoryPolicyStore;
using uvpp::signaling::MemoryTicketRegistry;
using uvpp::signaling::Message;
using uvpp::signaling::Negotiate;
using uvpp::signaling::NegotiateAnswer;
using uvpp::signaling::NegotiateCancel;
using uvpp::signaling::NegotiationClient;
using uvpp::signaling::NegotiationService;
using uvpp::signaling::PolicyDocument;
using uvpp::signaling::PolicyService;
using uvpp::signaling::QueryClient;
using uvpp::signaling::QueryService;
using uvpp::signaling::Replica;
using uvpp::signaling::ReplicaState;
using uvpp::signaling::Server;
using uvpp::signaling::ServerOptions;
using uvpp::signaling::ServiceChain;
using uvpp::signaling::Status;
using uvpp::signaling::TicketClaims;

constexpr int kPending = 1 << 30;
constexpr const char* kFile = "https://cdn.example.com/a.mp4";
constexpr std::uint32_t kBlock = 3;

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

// ---------------------------------------------------------------------------
// 节点：目录 + 查询 + 协商 + 策略，四件套串在一条 `ServiceChain` 上
// ---------------------------------------------------------------------------

struct Node {
  std::shared_ptr<MemoryCatalogStore> store;
  std::shared_ptr<MemoryPolicyStore> policies;
  std::shared_ptr<MemoryTicketRegistry> registry;
  std::shared_ptr<HmacTicketSigner> signer;
  std::shared_ptr<CatalogService> catalog;
  std::shared_ptr<QueryService> query;
  std::shared_ptr<NegotiationService> negotiate;
  std::shared_ptr<PolicyService> policy;
  std::shared_ptr<Server> server;
  unsigned short port = 0;
};

bool StartNode(LoopThread& thread, Node* node) {
  bool started = false;
  thread.RunInLoopSync([&]() {
    node->store = std::make_shared<MemoryCatalogStore>();
    node->policies = std::make_shared<MemoryPolicyStore>();
    node->registry = std::make_shared<MemoryTicketRegistry>();
    auto signer = HmacTicketSigner::Create("current-key", "");
    if (!signer) {
      return;
    }
    node->signer = *signer;

    auto catalog = CatalogService::Create(node->store);
    if (!catalog) {
      return;
    }
    node->catalog = *catalog;

    QueryService::Deps query_deps;
    query_deps.store = node->store;
    query_deps.tickets = node->signer;
    auto query = QueryService::Create(query_deps);
    if (!query) {
      return;
    }
    node->query = *query;

    auto routing = std::make_shared<uvpp::signaling::MemoryRoutingStore>();

    NegotiationService::Deps negotiation_deps;
    negotiation_deps.routing = routing;
    negotiation_deps.tickets = node->signer;
    negotiation_deps.registry = node->registry;
    negotiation_deps.policy = node->policies;
    uvpp::signaling::NegotiationOptions negotiation_options;
    negotiation_options.answer_timeout = 400ms;
    auto negotiate = NegotiationService::Create(negotiation_deps, negotiation_options);
    if (!negotiate) {
      return;
    }
    node->negotiate = *negotiate;

    auto policy = PolicyService::Create(node->policies);
    if (!policy) {
      return;
    }
    node->policy = *policy;

    auto chain = ServiceChain::Create({node->catalog, node->query, node->negotiate, node->policy});
    if (!chain) {
      return;
    }

    ServerOptions options;
    options.bind = Endpoint::LoopbackIpv4(0);
    options.node = "n1";
    options.heartbeat = 200ms;
    options.idle_timeout = 10s;
    uvpp::signaling::ServerDependencies server_deps;
    server_deps.clients = std::make_shared<uvpp::signaling::MemoryClientStore>();
    server_deps.routing = routing;
    server_deps.ids = std::make_shared<uvpp::signaling::SnowflakeIds>(7);
    server_deps.auth = std::make_shared<TestAuth>();
    server_deps.service = *chain;
    auto created = Server::Create(thread.loop(), options, server_deps);
    if (!created) {
      return;
    }
    node->server = *created;
    node->port = node->server->local_endpoint().port();

    node->query->AttachServer(node->server);
    node->query->AttachCatalog(node->catalog);
    node->negotiate->AttachServer(node->server);
    node->policy->AttachServer(node->server);

    UVPP_GO(thread.loop(), node->server->Serve());
    started = true;
  });
  return started;
}

std::shared_ptr<Client> MakeClient(LoopThread& thread, unsigned short port, const char* user) {
  std::shared_ptr<Client> client;
  thread.RunInLoopSync([&]() {
    ClientOptions options;
    options.server = Endpoint::LoopbackIpv4(port);
    options.token = std::string("good:") + user;
    options.device_hint = user;
    auto created = Client::Create(thread.loop(), options);
    if (created) {
      client = *created;
    }
  });
  return client;
}

void Spawn(LoopThread& thread, Task<void> task) {
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), std::move(task)); });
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

Replica ReplicaOf(std::uint32_t block, std::uint32_t quality, ReplicaState state) {
  Replica replica;
  replica.file_id = kFile;
  replica.block_id = block;
  replica.hash = "hash";
  replica.size = 1024;
  replica.quality = quality;
  replica.state = state;
  replica.lease_s = 600;
  return replica;
}

TicketClaims ClaimsFor(const ClientId& issuer, const ClientId& peer, std::uint32_t block) {
  TicketClaims claims;
  claims.p2p_session_id = "0123456789abcdef";
  claims.issuer = issuer;
  claims.peer = peer;
  claims.file_id = kFile;
  claims.block_id = block;
  claims.expires_unix = uvpp::UnixSeconds() + 60;
  return claims;
}

// ---------------------------------------------------------------------------
// 1. 正常路径：转发、回答、票据只花一次
// ---------------------------------------------------------------------------

struct Happy {
  std::shared_ptr<Client> publisher;  // A：持有副本，回答协商
  std::shared_ptr<Client> requester;  // B：发起协商
  std::shared_ptr<CatalogClient> catalog;
  std::shared_ptr<QueryClient> query;
  std::shared_ptr<NegotiationClient> answerer;   // A 侧：回答
  std::shared_ptr<NegotiationClient> negotiation;  // B 侧：发起
  ClientId publisher_id;

  uvpp_test::Cell<int> connect_status{kPending};
  uvpp_test::Cell<int> offers_status{kPending};
  uvpp_test::Cell<int> answered{kPending};   // A 收到并回答了一条
  uvpp_test::Cell<int> negotiated{kPending};  // B 的结论
  uvpp_test::Cell<unsigned> answer_body_ok{0};
  uvpp_test::Cell<unsigned> second_status{kPending};
  uvpp_test::Cell<unsigned> forwarded_peer_is_b{0};
  uvpp_test::Cell<unsigned> ticket_stripped{0};
  uvpp_test::Cell<unsigned> forward_body{0};
  uvpp_test::Text seen_neg_id;
};

Task<void> AnswerOnce(Happy* t) {
  uvpp::Deadline deadline(uvpp::Loop::Current(), 5s);
  auto envelope = co_await t->publisher->Receive(deadline.Token());
  if (!envelope) {
    t->answered = envelope.error();
    co_return;
  }
  auto parsed = uvpp::signaling::ParseMessage(*envelope);
  if (!parsed) {
    t->answered = -1;
    co_return;
  }
  auto* negotiate = std::get_if<Negotiate>(&*parsed);
  if (negotiate == nullptr) {
    t->answered = -2;
    co_return;
  }
  // 转发方向必须：`peer` 是发起方、`neg_id` 有值、**票据为空**。
  t->forwarded_peer_is_b = negotiate->peer.valid() && negotiate->peer != t->publisher_id ? 1 : 0;
  t->ticket_stripped = negotiate->ticket.empty() ? 1 : 0;
  t->forward_body = negotiate->body == "hello-from-b" ? 1 : 0;
  t->seen_neg_id.assign(negotiate->neg_id.c_str(), negotiate->neg_id.size());

  NegotiateAnswer answer;
  answer.p2p_session_id = negotiate->p2p_session_id;
  answer.neg_id = negotiate->neg_id;
  answer.status = Status::kOk;
  answer.body = "hello-from-a";
  auto sent = t->answerer->Respond(answer);
  t->answered = sent ? 0 : sent.error();
}

Task<void> RunHappy(Happy* t) {
  auto connected = co_await t->requester->Connect();
  if (!connected) {
    t->connect_status = connected.error();
    co_return;
  }
  auto offers = co_await t->query->Query(kFile, kBlock);
  if (!offers || offers->offers.empty() || offers->status != Status::kOk) {
    t->offers_status = offers ? static_cast<int>(offers->status) : offers.error();
    co_return;
  }
  t->offers_status = 0;

  Negotiate request;
  request.p2p_session_id = offers->p2p_session_id;
  request.peer = t->publisher_id;
  request.file_id = kFile;
  request.block_id = kBlock;
  request.ticket = offers->offers.front().ticket;
  request.body = "hello-from-b";

  auto answer = co_await t->negotiation->Negotiate(request);
  if (!answer) {
    t->negotiated = answer.error();
  } else {
    t->negotiated = static_cast<int>(answer->status);
    t->answer_body_ok = answer->body == "hello-from-a" ? 1 : 0;
  }

  // 同一张票再来一次：一次性台账必须挡住（`Precheck` 的 Consume）。
  auto again = co_await t->negotiation->Negotiate(request);
  t->second_status = again ? static_cast<unsigned>(again->status) : 0xFFFFu;
}

UVPP_TEST(negotiate, happy_path_relays_answers_and_spends_the_ticket) {
  LoopThread thread("uvpp.negotiate.happy");
  CHECK_EQ(thread.Start(), 0);

  Node node;
  CHECK_TRUE(StartNode(thread, &node));

  Happy state;
  state.publisher = MakeClient(thread, node.port, "publisher");
  state.requester = MakeClient(thread, node.port, "requester");
  CHECK_TRUE(state.publisher != nullptr);
  CHECK_TRUE(state.requester != nullptr);

  thread.RunInLoopSync([&]() {
    auto catalog = CatalogClient::Create(state.publisher);
    if (catalog) {
      state.catalog = *catalog;
    }
  });
  CHECK_TRUE(state.catalog != nullptr);

  // 发布者上线并声明持有这一块。
  ClientId publisher_id;
  uvpp_test::Cell<int> publisher_status{kPending};
  Spawn(thread, ConnectInto(state.publisher, &publisher_id, &publisher_status));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return publisher_status.get() != kPending; }, 10s));
  CHECK_EQ(publisher_status.get(), 0);
  state.publisher_id = publisher_id;

  uvpp_test::Cell<int> flushed{kPending};
  Spawn(thread, [](Happy* s, uvpp_test::Cell<int>* out) -> Task<void> {
    s->catalog->Set(ReplicaOf(kBlock, 0, ReplicaState::kAvailable));
    auto result = co_await s->catalog->FlushAll();
    *out = result ? 0 : result.error();
  }(&state, &flushed));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return flushed.get() != kPending; }, 5s));
  CHECK_EQ(flushed.get(), 0);

  thread.RunInLoopSync([&]() {
    auto answerer = NegotiationClient::Create(state.publisher);
    if (answerer) {
      state.answerer = *answerer;
    }
    auto query = QueryClient::Create(state.requester);
    if (query) {
      state.query = *query;
    }
    auto negotiation = NegotiationClient::Create(state.requester);
    if (negotiation) {
      state.negotiation = *negotiation;
    }
  });
  CHECK_TRUE(state.answerer != nullptr);
  CHECK_TRUE(state.query != nullptr);
  CHECK_TRUE(state.negotiation != nullptr);

  Spawn(thread, AnswerOnce(&state));
  Spawn(thread, RunHappy(&state));

  CHECK_TRUE(uvpp_test::WaitFor(
      [&] {
        return state.negotiated.get() != kPending && state.second_status.get() != kPending &&
               state.answered.get() != kPending;
      },
      15s));
  CHECK_EQ(state.offers_status.get(), 0);
  CHECK_EQ(state.answered.get(), 0);
  CHECK_EQ(state.negotiated.get(), static_cast<int>(Status::kOk));
  CHECK_EQ(state.answer_body_ok.get(), 1u);
  // 服务端注入的 `neg_id` 必须非空：对端回答时就靠它配对。
  CHECK_TRUE(!std::string(state.seen_neg_id).empty());
  CHECK_EQ(state.forwarded_peer_is_b.get(), 1u);
  CHECK_EQ(state.ticket_stripped.get(), 1u);
  CHECK_EQ(state.forward_body.get(), 1u);
  // 第二次用同一张票：`kP2pDenied`（票已兑现），不是超时也不是成功。
  CHECK_TRUE(state.second_status.get() == static_cast<unsigned>(Status::kP2pDenied));

  const auto stats = node.negotiate->stats();
  CHECK_EQ(stats.requested, 2u);
  CHECK_EQ(stats.relayed, 1u);
  CHECK_EQ(stats.answered, 1u);
  CHECK_TRUE(stats.ticket_rejected >= 1u);
  CHECK_EQ(stats.pending, 0u);

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 2. 预校验：对端不在线、自己被禁 P2P、对端被阻断
// ---------------------------------------------------------------------------
//
// 三次预校验**共用同一个已连接的客户端**，策略在协程里就地改：`ClientId` 只有在
// 握手之后才有效，测试线程提前拿到的 id 是空值，`Set()` 会以 `UV_EINVAL` 拒绝——
// 这类"测试自己踩的坑"如果不写清楚，下次重写还会踩。

// 一条协商请求（不带 lambda 协程：lambda 闭合对象是临时值，内部协程挂起后
// 它所在的那一句已经结束，指针就成了悬垂——本仓库已经在这上面栽过一次）。
Task<Result<NegotiateAnswer>> NegotiateTo(NegotiationClient* client, std::string ticket,
                                          const ClientId& peer) {
  Negotiate request;
  request.p2p_session_id = "0123456789abcdef";
  request.file_id = kFile;
  request.block_id = kBlock;
  request.peer = peer;
  request.ticket = std::move(ticket);
  auto answer = co_await client->Negotiate(request);
  co_return answer;
}

struct Deny {
  Node* node = nullptr;
  std::shared_ptr<Client> peer;
  std::shared_ptr<Client> requester;
  std::shared_ptr<NegotiationClient> negotiation;
  ClientId ghost;
  ClientId peer_id;
  uvpp_test::Cell<int> offline{kPending};
  uvpp_test::Cell<int> self_denied{kPending};
  uvpp_test::Cell<int> peer_blocked{kPending};
  uvpp_test::Cell<int> done{kPending};
};

Task<void> RunDeny(Deny* t) {
  const ClientId self = t->requester->client_id();

  auto ticket_for = [&](const ClientId& peer) -> std::string {
    auto signed_ticket = t->node->signer->Sign(ClaimsFor(self, peer, kBlock), uvpp::UnixSeconds());
    return signed_ticket ? *signed_ticket : std::string{};
  };

  // 注意这里的写法：**所有局部对象都留在同一个作用域里**，不嵌套花括号。
  // GCC 11 在处理"协程里嵌套作用域的临时对象"时会把它复制到帧里另一处再析构，
  // 而 `std::string` 的 SSO 缓冲指针还指在旧位置——析构时报 `free(): invalid
  // pointer`，栈看起来像库里的 bug（新库第一次踩这个坑会往错的方向查很久）。
  PolicyDocument document;
  document.allow_p2p = true;

  // (a) 对端不在线：路由表里没有它。
  auto answer = co_await NegotiateTo(t->negotiation.get(), ticket_for(t->ghost), t->ghost);
  t->offline = answer ? static_cast<int>(answer->status) : answer.error();

  // (b) 自己被禁 P2P：票据是真的、对端也在线，仍然不许谈。
  document.allow_p2p = false;
  auto stored = co_await t->node->policies->Set(self, document);
  if (!stored) {
    t->self_denied = stored.error();
    co_return;
  }
  answer = co_await NegotiateTo(t->negotiation.get(), ticket_for(t->peer_id), t->peer_id);
  t->self_denied = answer ? static_cast<int>(answer->status) : answer.error();

  // (c) 对端被阻断：把自己解禁，再把对端封掉。
  document.allow_p2p = true;
  auto reset = co_await t->node->policies->Set(self, document);
  if (!reset) {
    t->peer_blocked = reset.error();
    co_return;
  }
  auto blocked = co_await t->node->policies->Block(t->peer_id, 0);
  if (!blocked) {
    t->peer_blocked = blocked.error();
    co_return;
  }
  answer = co_await NegotiateTo(t->negotiation.get(), ticket_for(t->peer_id), t->peer_id);
  t->peer_blocked = answer ? static_cast<int>(answer->status) : answer.error();
  t->done = 0;
}

UVPP_TEST(negotiate, offline_and_policy_denials_are_decided_before_forwarding) {
  LoopThread thread("uvpp.negotiate.deny");
  CHECK_EQ(thread.Start(), 0);

  Node node;
  CHECK_TRUE(StartNode(thread, &node));

  Deny state;
  state.node = &node;
  state.peer = MakeClient(thread, node.port, "peer");
  state.requester = MakeClient(thread, node.port, "requester");
  CHECK_TRUE(state.peer != nullptr);
  CHECK_TRUE(state.requester != nullptr);

  // 一个合法的、但从来没连上来的 ClientId。
  state.ghost.bytes = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};

  ClientId peer_id;
  uvpp_test::Cell<int> peer_status{kPending};
  Spawn(thread, ConnectInto(state.peer, &peer_id, &peer_status));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return peer_status.get() != kPending; }, 10s));
  CHECK_EQ(peer_status.get(), 0);

  ClientId requester_id;
  uvpp_test::Cell<int> requester_status{kPending};
  Spawn(thread, ConnectInto(state.requester, &requester_id, &requester_status));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return requester_status.get() != kPending; }, 10s));
  CHECK_EQ(requester_status.get(), 0);
  state.peer_id = peer_id;

  thread.RunInLoopSync([&]() {
    auto created = NegotiationClient::Create(state.requester);
    if (created) {
      state.negotiation = *created;
    }
  });
  CHECK_TRUE(state.negotiation != nullptr);

  Spawn(thread, RunDeny(&state));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return state.done.get() != kPending; }, 15s));
  CHECK_EQ(state.offline.get(), static_cast<int>(Status::kPeerOffline));
  CHECK_EQ(state.self_denied.get(), static_cast<int>(Status::kP2pDenied));
  CHECK_EQ(state.peer_blocked.get(), static_cast<int>(Status::kP2pDenied));

  // 三次预校验失败都不该留下挂起项，也不该有对端被打扰。
  // 计数器和存储只在 loop 线程上读写：从测试线程直接读会和 loop 里的写入抢同一个
  // `std::map`，ASan 会把它报成"释放了不属于自己的内存"（真凶是数据竞争）。
  std::size_t pending = 0;
  std::size_t relayed = 0;
  std::uint64_t offline_count = 0;
  std::uint64_t denied = 0;
  std::size_t blocked = 0;
  thread.RunInLoopSync([&]() {
    const auto snapshot = node.negotiate->stats();
    pending = snapshot.pending;
    relayed = snapshot.relayed;
    offline_count = snapshot.peer_offline;
    denied = snapshot.denied;
    blocked = node.policies->blocked_count();
  });
  CHECK_EQ(pending, 0u);
  CHECK_EQ(relayed, 0u);
  CHECK_TRUE(offline_count >= 1u);
  CHECK_TRUE(denied >= 2u);
  CHECK_EQ(blocked, 1u);

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 3. 超时 + 兜底：对端收到却不回答
// ---------------------------------------------------------------------------

struct Timeout {
  Node* node = nullptr;
  std::shared_ptr<Client> silent;     // A：在线但从不回答
  std::shared_ptr<Client> requester;  // B：发起
  std::shared_ptr<NegotiationClient> negotiation;
  ClientId silent_id;
  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Cell<unsigned> fallback_kind{kPending};
  uvpp_test::Cell<unsigned> fallback_port{0};
};

Task<void> RunTimeout(Timeout* t, Endpoint relay) {
  const ClientId self = t->requester->client_id();

  // 兜底来自策略：给发起方配一个中继（`PolicyDocument::relay`）。
  // 局部对象不放进嵌套作用域——理由见 `RunDeny` 顶部的注释（GCC 11 协程 + 临时对象）。
  PolicyDocument document;
  document.relay.push_back(relay);
  auto stored = co_await t->node->policies->Set(self, document);
  if (!stored) {
    t->status = stored.error();
    co_return;
  }

  auto signed_ticket = t->node->signer->Sign(ClaimsFor(self, t->silent_id, kBlock), uvpp::UnixSeconds());
  if (!signed_ticket) {
    t->status = signed_ticket.error();
    co_return;
  }
  Negotiate request;
  request.p2p_session_id = "0123456789abcdef";
  request.peer = t->silent_id;
  request.file_id = kFile;
  request.block_id = kBlock;
  request.ticket = *signed_ticket;
  auto answer = co_await t->negotiation->Negotiate(request);
  if (!answer) {
    t->status = answer.error();
    co_return;
  }
  t->status = static_cast<int>(answer->status);
  t->fallback_kind = static_cast<unsigned>(answer->fallback_kind);
  t->fallback_port = answer->fallback.port();
}

UVPP_TEST(negotiate, timeout_replies_and_offers_the_relay_fallback) {
  LoopThread thread("uvpp.negotiate.timeout");
  CHECK_EQ(thread.Start(), 0);

  const Endpoint relay = Endpoint::FromString("198.51.100.9:3478");
  Node node;
  CHECK_TRUE(StartNode(thread, &node));

  Timeout state;
  state.node = &node;
  state.silent = MakeClient(thread, node.port, "silent");
  state.requester = MakeClient(thread, node.port, "requester");
  CHECK_TRUE(state.silent != nullptr);
  CHECK_TRUE(state.requester != nullptr);

  ClientId silent_id;
  uvpp_test::Cell<int> silent_status{kPending};
  Spawn(thread, ConnectInto(state.silent, &silent_id, &silent_status));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return silent_status.get() != kPending; }, 10s));
  CHECK_EQ(silent_status.get(), 0);
  state.silent_id = silent_id;

  ClientId requester_id;
  uvpp_test::Cell<int> requester_status{kPending};
  Spawn(thread, ConnectInto(state.requester, &requester_id, &requester_status));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return requester_status.get() != kPending; }, 10s));
  CHECK_EQ(requester_status.get(), 0);

  thread.RunInLoopSync([&]() {
    auto created = NegotiationClient::Create(state.requester);
    if (created) {
      state.negotiation = *created;
    }
  });
  CHECK_TRUE(state.negotiation != nullptr);

  Spawn(thread, RunTimeout(&state, relay));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return state.status.get() != kPending; }, 10s));
  CHECK_EQ(state.status.get(), static_cast<int>(Status::kTimeout));
  CHECK_EQ(state.fallback_kind.get(), static_cast<unsigned>(FallbackKind::kRelay));
  CHECK_EQ(state.fallback_port.get(), relay.port());

  std::uint64_t timed_out = 0;
  std::uint64_t fallback = 0;
  std::size_t pending = 0;
  thread.RunInLoopSync([&]() {
    const auto snapshot = node.negotiate->stats();
    timed_out = snapshot.timed_out;
    fallback = snapshot.fallback_offered;
    pending = snapshot.pending;
  });
  CHECK_EQ(timed_out, 1u);
  CHECK_TRUE(fallback >= 1u);
  CHECK_EQ(pending, 0u);

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 4. 撤回：两边都收到结论，且**发起方那条挂起的请求**也必须结束
// ---------------------------------------------------------------------------
//
// 这是最容易漏的一条：`Cancel()` 自己是一条请求，它拿到 `kCancelled` 不代表那条还挂
// 着的 `Negotiate()` 也有结论。少了代答，同一个客户端对同一次尝试会看到两个互相矛盾
// 的结果（撤回成功 / 协商超时）。

struct CancelPeer {
  std::shared_ptr<Client> client;
  uvpp_test::Cell<int> got{kPending};
  uvpp_test::Cell<int> notice{kPending};
  std::string neg_id;
};

Task<void> ReadNegotiate(CancelPeer* t) {
  uvpp::Deadline deadline(uvpp::Loop::Current(), 5s);
  auto envelope = co_await t->client->Receive(deadline.Token());
  if (!envelope) {
    t->got = envelope.error();
    co_return;
  }
  auto parsed = uvpp::signaling::ParseMessage(*envelope);
  if (!parsed) {
    t->got = -1;
    co_return;
  }
  auto* negotiate = std::get_if<Negotiate>(&*parsed);
  if (negotiate == nullptr) {
    t->got = -2;
    co_return;
  }
  t->neg_id = negotiate->neg_id;
  t->got = 0;
}

Task<void> ReadCancelNotice(CancelPeer* t) {
  uvpp::Deadline deadline(uvpp::Loop::Current(), 5s);
  auto envelope = co_await t->client->Receive(deadline.Token());
  if (!envelope) {
    t->notice = envelope.error();
    co_return;
  }
  auto parsed = uvpp::signaling::ParseMessage(*envelope);
  if (!parsed) {
    t->notice = -1;
    co_return;
  }
  auto* cancel = std::get_if<NegotiateCancel>(&*parsed);
  t->notice = cancel != nullptr && cancel->reason == Status::kCancelled ? 0 : -2;
}

struct CancelInitiator {
  std::shared_ptr<NegotiationClient> negotiation;
  std::string ticket;
  ClientId peer;
  uvpp_test::Cell<int> negotiated{kPending};
  uvpp_test::Cell<int> cancelled{kPending};
};

Task<void> StartNegotiate(CancelInitiator* t) {
  Negotiate request;
  request.p2p_session_id = "0123456789abcdef";
  request.peer = t->peer;
  request.file_id = kFile;
  request.block_id = kBlock;
  request.ticket = t->ticket;
  request.body = "hello";
  auto answer = co_await t->negotiation->Negotiate(request);
  t->negotiated = answer ? static_cast<int>(answer->status) : answer.error();
}

UVPP_TEST(negotiate, cancel_ends_both_sides) {
  LoopThread thread("uvpp.negotiate.cancel");
  CHECK_EQ(thread.Start(), 0);

  Node node;
  CHECK_TRUE(StartNode(thread, &node));

  std::shared_ptr<Client> peer = MakeClient(thread, node.port, "peer");
  std::shared_ptr<Client> requester = MakeClient(thread, node.port, "requester");
  CHECK_TRUE(peer != nullptr);
  CHECK_TRUE(requester != nullptr);

  ClientId peer_id;
  uvpp_test::Cell<int> peer_status{kPending};
  Spawn(thread, ConnectInto(peer, &peer_id, &peer_status));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return peer_status.get() != kPending; }, 10s));
  CHECK_EQ(peer_status.get(), 0);

  ClientId requester_id;
  uvpp_test::Cell<int> requester_status{kPending};
  Spawn(thread, ConnectInto(requester, &requester_id, &requester_status));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return requester_status.get() != kPending; }, 10s));
  CHECK_EQ(requester_status.get(), 0);

  auto signed_ticket = node.signer->Sign(ClaimsFor(requester_id, peer_id, kBlock), uvpp::UnixSeconds());
  CHECK_TRUE(static_cast<bool>(signed_ticket));

  std::shared_ptr<NegotiationClient> negotiation;
  thread.RunInLoopSync([&]() {
    auto created = NegotiationClient::Create(requester);
    if (created) {
      negotiation = *created;
    }
  });
  CHECK_TRUE(negotiation != nullptr);

  CancelInitiator initiator;
  initiator.negotiation = negotiation;
  initiator.ticket = *signed_ticket;
  initiator.peer = peer_id;

  CancelPeer peer_state;
  peer_state.client = peer;

  Spawn(thread, StartNegotiate(&initiator));
  Spawn(thread, ReadNegotiate(&peer_state));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return peer_state.got.get() != kPending; }, 10s));
  CHECK_EQ(peer_state.got.get(), 0);
  CHECK_TRUE(!peer_state.neg_id.empty());

  // 对端还没回答，发起方撤回。
  Spawn(thread, ReadCancelNotice(&peer_state));

  std::string neg_id = peer_state.neg_id;
  uvpp_test::Cell<int> cancel_status{kPending};
  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](NegotiationClient* client, std::string id,
                              uvpp_test::Cell<int>* out) -> Task<void> {
      auto answer = co_await client->Cancel("0123456789abcdef", std::move(id));
      *out = answer ? static_cast<int>(answer->status) : answer.error();
    }(negotiation.get(), std::move(neg_id), &cancel_status));
  });

  CHECK_TRUE(uvpp_test::WaitFor(
      [&] {
        return cancel_status.get() != kPending && initiator.negotiated.get() != kPending &&
               peer_state.notice.get() != kPending;
      },
      15s));
  CHECK_EQ(cancel_status.get(), static_cast<int>(Status::kCancelled));
  CHECK_EQ(initiator.negotiated.get(), static_cast<int>(Status::kCancelled));
  CHECK_EQ(peer_state.notice.get(), 0);

  std::uint64_t cancelled = 0;
  std::size_t pending = 0;
  thread.RunInLoopSync([&]() {
    const auto snapshot = node.negotiate->stats();
    cancelled = snapshot.cancelled;
    pending = snapshot.pending;
  });
  CHECK_EQ(cancelled, 1u);
  CHECK_EQ(pending, 0u);

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 5. 策略：拉取 + 紧急阻断的推送
// ---------------------------------------------------------------------------

struct PolicyPull {
  Node* node = nullptr;
  std::shared_ptr<Client> client;
  uvpp_test::Cell<int> pulled{kPending};
  uvpp_test::Cell<unsigned> allow_p2p{2};
  uvpp_test::Cell<unsigned> relay_count{0};
  uvpp_test::Cell<unsigned> pushed_allow_p2p{2};
  uvpp_test::Cell<unsigned> push_ok{0};
};

Task<void> RunPolicyPull(PolicyPull* t, Endpoint relay) {
  const ClientId self = t->client->client_id();

  // 先配好（含一个中继）：拉扯要能读到配置，而不是读到默认值。
  PolicyDocument document;
  document.relay.push_back(relay);
  auto stored = co_await t->node->policies->Set(self, document);
  if (!stored) {
    t->pulled = stored.error();
    co_return;
  }

  uvpp::signaling::Unknown request;
  request.type = uvpp::signaling::MessageType::kPolicy;
  auto reply = co_await t->client->Request(Message{request});
  if (!reply) {
    t->pulled = reply.error();
    co_return;
  }
  auto* unknown = std::get_if<uvpp::signaling::Unknown>(&*reply);
  if (unknown == nullptr) {
    t->pulled = -2;
    co_return;
  }
  auto pulled = uvpp::signaling::ParsePolicy(unknown->body);
  if (!pulled) {
    t->pulled = pulled.error();
    co_return;
  }
  t->allow_p2p = pulled->allow_p2p ? 1 : 0;
  t->relay_count = static_cast<unsigned>(pulled->relay.size());
  t->pulled = 0;

  // 阻断之后服务端会推一条"你被封了"：它的 `allow_p2p` 必须是 false。
  auto blocked = co_await t->node->policy->Block(self);
  if (!blocked || !*blocked) {
    t->push_ok = 0;
    co_return;
  }

  uvpp::Deadline deadline(uvpp::Loop::Current(), 5s);
  auto push = co_await t->client->Receive(deadline.Token());
  if (!push) {
    t->push_ok = 0;
    co_return;
  }
  auto parsed = uvpp::signaling::ParseMessage(*push);
  auto* pushed = parsed ? std::get_if<uvpp::signaling::Unknown>(&*parsed) : nullptr;
  if (pushed == nullptr || pushed->type != uvpp::signaling::MessageType::kPolicy) {
    t->push_ok = 0;
    co_return;
  }
  auto pinned = uvpp::signaling::ParsePolicy(pushed->body);
  if (!pinned) {
    t->push_ok = 0;
    co_return;
  }
  t->pushed_allow_p2p = pinned->allow_p2p ? 1 : 0;
  t->push_ok = 1;
}

UVPP_TEST(policy, pull_then_emergency_block_pushes_allow_p2p_false) {
  LoopThread thread("uvpp.policy.pull");
  CHECK_EQ(thread.Start(), 0);

  const Endpoint relay = Endpoint::FromString("198.51.100.9:3478");
  Node node;
  CHECK_TRUE(StartNode(thread, &node));

  PolicyPull state;
  state.node = &node;
  state.client = MakeClient(thread, node.port, "puller");
  CHECK_TRUE(state.client != nullptr);

  ClientId id;
  uvpp_test::Cell<int> connected{kPending};
  Spawn(thread, ConnectInto(state.client, &id, &connected));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return connected.get() != kPending; }, 10s));
  CHECK_EQ(connected.get(), 0);

  Spawn(thread, RunPolicyPull(&state, relay));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return state.push_ok.get() != 0; }, 15s));
  CHECK_EQ(state.pulled.get(), 0);
  CHECK_EQ(state.allow_p2p.get(), 1u);
  CHECK_EQ(state.relay_count.get(), 1u);
  CHECK_EQ(state.push_ok.get(), 1u);
  CHECK_EQ(state.pushed_allow_p2p.get(), 0u);
  std::uint64_t blocks = 0;
  std::size_t blocked = 0;
  thread.RunInLoopSync([&]() {
    blocks = node.policy->stats().blocks;
    blocked = node.policies->blocked_count();
  });
  CHECK_EQ(blocks, 1u);
  CHECK_EQ(blocked, 1u);

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 6. 线格式：三种消息往返 + 兜底形状的拒绝
// ---------------------------------------------------------------------------

UVPP_TEST(negotiate, messages_round_trip_and_bad_fallback_is_rejected) {
  Negotiate negotiate;
  negotiate.p2p_session_id = "0123456789abcdef";
  negotiate.neg_id = "fedcba9876543210";
  negotiate.peer.bytes = {1, 2, 3, 4, 5, 6, 7, 8};
  negotiate.file_id = kFile;
  negotiate.block_id = 7;
  negotiate.ticket = "ticket-blob";
  negotiate.body = std::string("\x00\x01\x02", 3);
  negotiate.flags = uvpp::signaling::negotiate_flags::kWantFallback;

  auto envelope = uvpp::signaling::MakeEnvelope(Message{negotiate});
  auto parsed = uvpp::signaling::ParseMessage(envelope);
  CHECK_TRUE(static_cast<bool>(parsed));
  auto* back = std::get_if<Negotiate>(&*parsed);
  CHECK_TRUE(back != nullptr);
  CHECK_EQ(back->p2p_session_id, std::string("0123456789abcdef"));
  CHECK_EQ(back->neg_id, std::string("fedcba9876543210"));
  CHECK_EQ(back->peer.ToString(), negotiate.peer.ToString());
  CHECK_EQ(back->block_id, 7u);
  CHECK_EQ(back->ticket, std::string("ticket-blob"));
  CHECK_EQ(back->body.size(), 3u);
  CHECK_EQ(back->flags, uvpp::signaling::negotiate_flags::kWantFallback);

  NegotiateAnswer answer;
  answer.p2p_session_id = negotiate.p2p_session_id;
  answer.neg_id = negotiate.neg_id;
  answer.status = Status::kTimeout;
  answer.fallback_kind = FallbackKind::kRelay;
  answer.fallback = Endpoint::FromString("198.51.100.9:3478");
  answer.detail = "no answer";
  auto answer_envelope = uvpp::signaling::MakeEnvelope(Message{answer});
  auto answer_back = uvpp::signaling::ParseMessage(answer_envelope);
  CHECK_TRUE(static_cast<bool>(answer_back));
  auto* decoded = std::get_if<NegotiateAnswer>(&*answer_back);
  CHECK_TRUE(decoded != nullptr);
  CHECK_EQ(static_cast<int>(decoded->status), static_cast<int>(Status::kTimeout));
  CHECK_EQ(static_cast<int>(decoded->fallback_kind), static_cast<int>(FallbackKind::kRelay));
  CHECK_EQ(decoded->fallback.port(), answer.fallback.port());
  CHECK_EQ(decoded->detail, std::string("no answer"));

  NegotiateCancel cancel;
  cancel.p2p_session_id = negotiate.p2p_session_id;
  cancel.neg_id = negotiate.neg_id;
  cancel.reason = Status::kCancelled;
  auto cancel_envelope = uvpp::signaling::MakeEnvelope(Message{cancel});
  auto cancel_back = uvpp::signaling::ParseMessage(cancel_envelope);
  CHECK_TRUE(static_cast<bool>(cancel_back));
  auto* cancel_decoded = std::get_if<NegotiateCancel>(&*cancel_back);
  CHECK_TRUE(cancel_decoded != nullptr);
  CHECK_EQ(static_cast<int>(cancel_decoded->reason), static_cast<int>(Status::kCancelled));

  // 声明了 `kRelay` 却不给地址：编解码层必须拒，否则调用方会去连一个无效端点。
  std::string body;
  uvpp::tlv::Writer writer(&body);
  writer.WriteUint(uvpp::signaling::tags::kStatus, static_cast<std::uint64_t>(Status::kOk));
  writer.WriteUint(uvpp::signaling::tags::kFallbackKind,
                   static_cast<std::uint64_t>(FallbackKind::kRelay));
  uvpp::signaling::Envelope bad;
  bad.type = uvpp::signaling::MessageType::kNegotiateAnswer;
  bad.body = std::move(body);
  auto rejected = uvpp::signaling::ParseMessage(bad);
  CHECK_TRUE(!rejected);
}

}  // namespace

#endif  // UVPP_HAS_FILTER_CRYPTO
