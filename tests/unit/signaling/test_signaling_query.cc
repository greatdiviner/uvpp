// signaling: query, one-time tickets, subscription push (v3.32).
//
// Three things this suite is really about:
//
//   * **Preference is a bitmask, and it must change the order.** If three different
//     preference sets produce the same order, the ranker is decoration and调度 has
//     no lever. The assertions are exact orders, not "contains".
//   * **A ticket is one-time because the registry remembers what was *spent*.** Signing
//     is stateless, so nothing can enumerate "what was issued" - only "what was
//     redeemed".
//   * **Push is triggered by the catalog, not by a query.** A replica going away
//     happens between two queries (lease expiry, node death), so the only honest
//     trigger is the目录 mutation itself.
//
// Every scenario is a free function taking one pointer: a coroutine frame keeps its
// closure only as a `this` pointer, and a temporary lambda dies at the first suspension.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::Error;
using uvpp::LoopThread;
using uvpp::Task;
using uvpp::signaling::CatalogClient;
using uvpp::signaling::CatalogService;
using uvpp::signaling::Client;
using uvpp::signaling::ClientId;
using uvpp::signaling::ClientOptions;
using uvpp::signaling::DefaultRanker;
using uvpp::signaling::Envelope;
// 票据签名是密码学操作，只在 UVPP_FILTER_CRYPTO=ON（UVPP_HAS_FILTER_CRYPTO）时编译。
// 这里一律用基类型，缺加密时用例自然跳过实现部分，测试文件本身仍可编译。
using uvpp::signaling::TicketSigner;
using uvpp::signaling::MemoryCatalogStore;
using uvpp::signaling::MemoryTicketRegistry;
using uvpp::signaling::Message;
using uvpp::signaling::Notify;
using uvpp::signaling::NotifyEvent;
using uvpp::signaling::NotifyFilter;
using uvpp::signaling::Offer;
using uvpp::signaling::Offers;
using uvpp::signaling::Query;
using uvpp::signaling::QueryClient;
using uvpp::signaling::QueryService;
using uvpp::signaling::RankInput;
using uvpp::signaling::Replica;
using uvpp::signaling::ReplicaState;
using uvpp::signaling::Server;
using uvpp::signaling::ServerOptions;
using uvpp::signaling::Service;
using uvpp::signaling::ServiceChain;
using uvpp::signaling::Session;
using uvpp::signaling::Status;
using uvpp::signaling::SubscribeOk;
using uvpp::signaling::TicketClaims;

constexpr int kPending = 1 << 30;

class TestAuth final : public uvpp::signaling::AuthVerifier {
 public:
  Task<uvpp::Result<uvpp::signaling::UserId>> Verify(
      std::string_view token, const ClientId* claimed) override {
    (void)claimed;
    if (token.rfind("good:", 0) != 0) {
      co_return Error(UV_EACCES);
    }
    co_return uvpp::signaling::UserId{std::string(token.substr(5))};
  }
};

/// 文件级 `file_id`：规范化 URL 字符串（不是长整型 id），见 `signaling.h` 的说明。
constexpr const char* kFile = "https://cdn.example.com/a.mp4";
constexpr std::uint32_t kBlock = 3;

// ---------------------------------------------------------------------------
// 1. 三档偏好 → 三种顺序（纯函数，不走网络）
// ---------------------------------------------------------------------------

Replica MakeReplica(std::uint32_t quality) {
  Replica replica;
  replica.file_id = kFile;
  replica.block_id = kBlock;
  replica.hash = "hash";
  replica.size = 1024;
  replica.quality = quality;
  return replica;
}

UVPP_TEST(query, preferences_reorder_the_candidates) {
  DefaultRanker ranker;
  const std::uint32_t lan_same_op = uvpp::signaling::quality_bits::kLan |
                                    (1u << uvpp::signaling::quality_bits::kOperatorShift);
  const std::uint32_t wan_same_op_fast = 1u << uvpp::signaling::quality_bits::kOperatorShift;
  const std::uint32_t lan_other_op_metered =
      uvpp::signaling::quality_bits::kLan | uvpp::signaling::quality_bits::kMetered |
      (2u << uvpp::signaling::quality_bits::kOperatorShift);

  // 20ms / 5ms / 60ms
  RankInput lan_same;
  lan_same.replica = MakeReplica(lan_same_op);
  lan_same.rtt_us = 20'000;
  lan_same.requester_operator = 1;
  RankInput wan_fast;
  wan_fast.replica = MakeReplica(wan_same_op_fast);
  wan_fast.rtt_us = 5'000;
  wan_fast.requester_operator = 1;
  RankInput metered;
  metered.replica = MakeReplica(lan_other_op_metered);
  metered.rtt_us = 60'000;
  metered.requester_operator = 1;

  // 偏好内网：局域网的两条都要排在上面，其中同运营商那条最高。
  lan_same.preference = uvpp::signaling::query_preference::kPreferLan;
  wan_fast.preference = lan_same.preference;
  metered.preference = lan_same.preference;
  const std::uint32_t s_lan_same = ranker.Score(lan_same);
  const std::uint32_t s_wan_fast = ranker.Score(wan_fast);
  const std::uint32_t s_metered = ranker.Score(metered);
  CHECK_TRUE(s_lan_same > s_metered);
  CHECK_TRUE(s_metered > s_wan_fast);

  // 偏好低延迟：两条都不在内网时，快的那条差距必须被**拉大**（不是简单加常数）。
  //
  // 为什么不去断言"5ms 的远端反超 20ms 的内网"：那在成本模型上是错的——同机房
  // 150k 的加分本来就不该被 15ms 的差距翻掉。偏好能拧的是这一维自己的斜率。
  RankInput fast_remote = wan_fast;
  RankInput slow_remote = wan_fast;
  slow_remote.rtt_us = 250'000;
  fast_remote.preference = 0;
  slow_remote.preference = 0;
  const std::int64_t gap_plain = static_cast<std::int64_t>(ranker.Score(fast_remote)) -
                                 static_cast<std::int64_t>(ranker.Score(slow_remote));
  fast_remote.preference = uvpp::signaling::query_preference::kPreferLowRtt;
  slow_remote.preference = fast_remote.preference;
  const std::int64_t gap_sharp = static_cast<std::int64_t>(ranker.Score(fast_remote)) -
                                 static_cast<std::int64_t>(ranker.Score(slow_remote));
  CHECK_TRUE(gap_plain > 0);
  CHECK_TRUE(gap_sharp > gap_plain);

  // 避开计费：计费那条掉到最低，且与"偏好内网"时的相对顺序不同。
  lan_same.preference = uvpp::signaling::query_preference::kAvoidMetered;
  wan_fast.preference = lan_same.preference;
  metered.preference = lan_same.preference;
  CHECK_TRUE(ranker.Score(metered) < ranker.Score(wan_fast));
  CHECK_TRUE(ranker.Score(metered) < ranker.Score(lan_same));

  // 边界：分数永远在 [0, 1'000'000]。
  RankInput worst;
  worst.replica = MakeReplica(uvpp::signaling::quality_bits::kMetered |
                              uvpp::signaling::quality_bits::kBusy);
  worst.replica.state = ReplicaState::kBusy;
  worst.rtt_us = 5'000'000;  // 5 秒
  worst.preference = uvpp::signaling::query_preference::kAvoidMetered;
  CHECK_TRUE(ranker.Score(worst) == 0);
  RankInput best;
  best.replica = MakeReplica(lan_same_op);
  best.rtt_us = 1;
  best.requester_operator = 1;
  best.preference = uvpp::signaling::query_preference::kPreferLan |
                    uvpp::signaling::query_preference::kPreferSameOperator |
                    uvpp::signaling::query_preference::kPreferLowRtt |
                    uvpp::signaling::query_preference::kAvoidMetered;
  CHECK_TRUE(ranker.Score(best) == DefaultRanker::kMaxScore);

  // 未知 RTT 不能被当成 0 延迟：同一个候选，报"测过 1ms"必须比"没测过"高。
  RankInput known_fast;
  known_fast.replica = MakeReplica(0);
  known_fast.rtt_us = 1'000;
  RankInput never_measured = known_fast;
  never_measured.rtt_us = 0;
  CHECK_TRUE(ranker.Score(never_measured) < ranker.Score(known_fast));
}

// ---------------------------------------------------------------------------
// 2. 票据一次性：靠"记住兑换过的"，不是"记住签发过的"
// ---------------------------------------------------------------------------

UVPP_TEST(query, a_ticket_can_only_be_spent_once) {
  auto registry = std::make_shared<MemoryTicketRegistry>();
  LoopThread thread("query-ticket");
  thread.Start();

  uvpp_test::Cell<int> first{kPending};
  uvpp_test::Cell<int> second{kPending};
  uvpp_test::Cell<int> third{kPending};

  struct State {
    std::shared_ptr<MemoryTicketRegistry> registry;
    uvpp_test::Cell<int>* first;
    uvpp_test::Cell<int>* second;
    uvpp_test::Cell<int>* third;
  } state{registry, &first, &second, &third};

  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](State* s) -> Task<void> {
      const std::int64_t now = 1'000;
      auto a = co_await s->registry->Consume("ticket-a", now);
      *s->first = a ? (*a ? 1 : 0) : a.error();
      auto b = co_await s->registry->Consume("ticket-a", now + 1);
      *s->second = b ? (*b ? 1 : 0) : b.error();
      auto c = co_await s->registry->Consume("ticket-b", now + 2);
      *s->third = c ? (*c ? 1 : 0) : c.error();
    }(&state));
  });

  CHECK_TRUE(uvpp_test::WaitFor([&] { return first.get() != kPending && second.get() != kPending &&
                                             third.get() != kPending; }, 5s));
  CHECK_EQ(first.get(), 1);
  CHECK_EQ(second.get(), 0);  // 同一张票第二次：兑换失败
  CHECK_EQ(third.get(), 1);   // 另一张票不受影响
  CHECK_EQ(registry->size(), 2u);
  // 回收只影响内存，不影响"用过就是用过"。
  CHECK_EQ(registry->Sweep(10'000, 60), 2u);

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 3. 端到端：候选 + 打分顺序 + 可校验的票据 + 三种结果码
// ---------------------------------------------------------------------------

struct Node {
  std::shared_ptr<MemoryCatalogStore> store;
  std::shared_ptr<CatalogService> catalog;
  std::shared_ptr<QueryService> query;
  std::shared_ptr<Server> server;
  unsigned short port = 0;
};

bool StartNode(LoopThread& thread, Node* node, std::shared_ptr<TicketSigner> signer) {
  bool started = false;
  thread.RunInLoopSync([&]() {
    node->store = std::make_shared<MemoryCatalogStore>();
    auto catalog = CatalogService::Create(node->store);
    if (!catalog) {
      return;
    }
    node->catalog = *catalog;

    QueryService::Deps deps;
    deps.store = node->store;
    deps.tickets = signer;
    auto query = QueryService::Create(deps);
    if (!query) {
      return;
    }
    node->query = *query;

    auto chain = ServiceChain::Create({node->catalog, node->query});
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
    server_deps.routing = std::make_shared<uvpp::signaling::MemoryRoutingStore>();
    server_deps.ids = std::make_shared<uvpp::signaling::SnowflakeIds>(7);
    server_deps.auth = std::make_shared<TestAuth>();
    server_deps.service = *chain;
    auto created = Server::Create(thread.loop(), options, server_deps);
    if (!created) {
      return;
    }
    node->server = *created;
    node->port = node->server->local_endpoint().port();
    // 顺序无关紧要，但两件都必须做：推送要 Server，注销要 Catalog。
    node->query->AttachServer(node->server);
    node->query->AttachCatalog(node->catalog);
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

/// 端到端场景的共享状态（协程帧里只能拿指针，所以全部放在这里）。
struct Offline {
  std::shared_ptr<Client> alice;  // 发布者：内网 + 同运营商
  std::shared_ptr<Client> bob;    // 发布者：计费出口
  std::shared_ptr<Client> carol;  // 请求方
  std::shared_ptr<CatalogClient> alice_catalog;
  std::shared_ptr<CatalogClient> bob_catalog;
  std::shared_ptr<QueryClient> carol_query;
  std::shared_ptr<TicketSigner> signer;

  ClientId alice_id;
  ClientId bob_id;

  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Cell<int> offers_status{kPending};
  uvpp_test::Cell<unsigned> offer_count{0};
  uvpp_test::Cell<unsigned> total{0};
  uvpp_test::Cell<unsigned> first_peer_lo{0};
  uvpp_test::Cell<unsigned> first_peer_hi{0};
  uvpp_test::Cell<unsigned> ticket_first{kPending};
  uvpp_test::Cell<unsigned> ticket_ok{0};
  uvpp_test::Cell<unsigned> ticket_peer_lo{0};
  uvpp_test::Cell<unsigned> ticket_peer_hi{0};
  uvpp_test::Cell<unsigned> session_id_shared{0};
  uvpp_test::Cell<unsigned> unknown_status{kPending};
  uvpp_test::Cell<unsigned> corrupt_status{kPending};
  uvpp_test::Cell<unsigned> busy_status{kPending};
};

Replica ReplicaOf(std::uint32_t block_id, std::uint32_t quality, ReplicaState state,
                  std::uint32_t lease_s) {
  Replica replica;
  replica.file_id = kFile;
  replica.block_id = block_id;
  replica.hash = "h3";
  replica.size = 1024 * 1024;
  replica.quality = quality;
  replica.state = state;
  replica.lease_s = lease_s;
  return replica;
}

Task<void> QueryFlow(Offline* t) {
  auto hello_a = co_await t->alice->Connect();
  if (!hello_a) {
    t->status = hello_a.error();
    co_return;
  }
  t->alice_id = t->alice->client_id();
  auto hello_b = co_await t->bob->Connect();
  if (!hello_b) {
    t->status = hello_b.error();
    co_return;
  }
  t->bob_id = t->bob->client_id();
  auto hello_c = co_await t->carol->Connect();
  if (!hello_c) {
    t->status = hello_c.error();
    co_return;
  }

  // 两个发布者各声明一块：Alice 是内网 + 运营商 1，Bob 是计费出口 + 运营商 2。
  t->alice_catalog->Set(ReplicaOf(kBlock, uvpp::signaling::quality_bits::kLan |
                                              (1u << uvpp::signaling::quality_bits::kOperatorShift),
                                  ReplicaState::kAvailable, 600));
  t->bob_catalog->Set(ReplicaOf(kBlock, uvpp::signaling::quality_bits::kMetered |
                                            (2u << uvpp::signaling::quality_bits::kOperatorShift),
                                ReplicaState::kAvailable, 600));
  auto flushed_a = co_await t->alice_catalog->FlushAll();
  if (!flushed_a) {
    t->status = flushed_a.error();
    co_return;
  }
  auto flushed_b = co_await t->bob_catalog->FlushAll();
  if (!flushed_b) {
    t->status = flushed_b.error();
    co_return;
  }

  // 偏好内网 + 同运营商 + 避开计费：Alice 必须排第一。
  Query first;
  first.file_id = kFile;
  first.block_id = kBlock;
  first.preference = uvpp::signaling::query_preference::kPreferLan |
                     uvpp::signaling::query_preference::kPreferSameOperator |
                     uvpp::signaling::query_preference::kAvoidMetered;
  first.operator_id = 1;
  auto offers = co_await t->carol_query->Query(first);
  if (!offers) {
    t->status = offers.error();
    co_return;
  }
  t->offers_status = static_cast<int>(offers->status);
  t->offer_count = static_cast<unsigned>(offers->offers.size());
  t->total = offers->total;
  if (!offers->offers.empty()) {
    const Offer& head = offers->offers.front();
    t->first_peer_lo = static_cast<unsigned>(head.peer.value() & 0xffffffffull);
    t->first_peer_hi = static_cast<unsigned>(head.peer.value() >> 32);
    t->ticket_first = 1;
    // 票据必须能验、且声明的是"这次请求、这一块、这个人"。
    auto claims = t->signer->Verify(head.ticket, std::chrono::duration_cast<std::chrono::seconds>(
                                                     std::chrono::system_clock::now().time_since_epoch())
                                                     .count());
    if (claims) {
      t->ticket_ok = claims->peer == head.peer && claims->issuer == t->carol->client_id() &&
                             claims->file_id == kFile && claims->block_id == kBlock &&
                             !claims->p2p_session_id.empty()
                         ? 1u
                         : 0u;
      t->ticket_peer_lo = static_cast<unsigned>(claims->peer.value() & 0xffffffffull);
      t->ticket_peer_hi = static_cast<unsigned>(claims->peer.value() >> 32);
    }
    // 同一次查询的所有票据属于同一个 `p2p_session_id`（一次拉取任务）。
    if (offers->offers.size() == 2) {
      t->session_id_shared = offers->offers[0].p2p_session_id == offers->offers[1].p2p_session_id &&
                                     offers->offers[0].p2p_session_id == offers->p2p_session_id
                                 ? 1u
                                 : 0u;
    }
  }

  // 三种结果码。
  Query missing;
  missing.file_id = "https://cdn.example.com/never-seen.bin";
  auto missing_reply = co_await t->carol_query->Query(missing);
  t->unknown_status = missing_reply ? static_cast<unsigned>(missing_reply->status) : 0xffffu;

  // 只有坏块：不报价，kNoReplica。
  t->alice_catalog->Set(ReplicaOf(9, 0, ReplicaState::kCorrupt, 600));
  auto corrupt_flush = co_await t->alice_catalog->FlushAll();
  if (!corrupt_flush) {
    t->status = corrupt_flush.error();
    co_return;
  }
  Query corrupt;
  corrupt.file_id = kFile;
  corrupt.block_id = 9;
  auto corrupt_reply = co_await t->carol_query->Query(corrupt);
  t->corrupt_status = corrupt_reply ? static_cast<unsigned>(corrupt_reply->status) : 0xffffu;

  // 只有忙块：给列表，但状态码说"再等等更划算"。
  t->alice_catalog->Set(ReplicaOf(11, 0, ReplicaState::kBusy, 600));
  auto busy_flush = co_await t->alice_catalog->FlushAll();
  if (!busy_flush) {
    t->status = busy_flush.error();
    co_return;
  }
  Query busy;
  busy.file_id = kFile;
  busy.block_id = 11;
  auto busy_reply = co_await t->carol_query->Query(busy);
  t->busy_status = busy_reply ? static_cast<unsigned>(busy_reply->status) : 0xffffu;

  t->status = 0;
  co_await t->alice->Close();
  co_await t->bob->Close();
  co_await t->carol->Close();
}

#if UVPP_HAS_FILTER_CRYPTO

using uvpp::signaling::HmacTicketSigner;

UVPP_TEST(query, offers_rank_and_tickets_verify) {
  LoopThread thread("query-offers");
  thread.Start();
  auto signer = HmacTicketSigner::Create("k1", "k0");
  CHECK_TRUE(signer.has_value());
  Node node;
  CHECK_TRUE(StartNode(thread, &node, *signer));

  Offline state;
  state.signer = *signer;
  state.alice = MakeClient(thread, node.port, "alice");
  state.bob = MakeClient(thread, node.port, "bob");
  state.carol = MakeClient(thread, node.port, "carol");
  CHECK_TRUE(state.alice && state.bob && state.carol);

  thread.RunInLoopSync([&]() {
    state.alice_catalog = *CatalogClient::Create(state.alice);
    state.bob_catalog = *CatalogClient::Create(state.bob);
    state.carol_query = *QueryClient::Create(state.carol);
  });

  Spawn(thread, QueryFlow(&state));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return state.status.get() != kPending; }, 30s));

  CHECK_EQ(state.status.get(), 0);
  CHECK_EQ(state.offers_status.get(), static_cast<int>(Status::kOk));
  CHECK_EQ(state.offer_count.get(), 2u);
  CHECK_EQ(state.total.get(), 2u);
  // Alice（内网 + 同运营商）排在 Bob（计费）前面。
  CHECK_EQ(state.first_peer_hi.get(), static_cast<unsigned>(state.alice_id.value() >> 32));
  CHECK_EQ(state.first_peer_lo.get(), static_cast<unsigned>(state.alice_id.value() & 0xffffffffull));
  CHECK_EQ(state.ticket_ok.get(), 1u);
  CHECK_EQ(state.ticket_peer_hi.get(), static_cast<unsigned>(state.alice_id.value() >> 32));
  CHECK_EQ(state.session_id_shared.get(), 1u);
  CHECK_EQ(state.unknown_status.get(), static_cast<unsigned>(Status::kResourceNotFound));
  CHECK_EQ(state.corrupt_status.get(), static_cast<unsigned>(Status::kNoReplica));
  CHECK_EQ(state.busy_status.get(), static_cast<unsigned>(Status::kSyncing));
  // 热度：同一块被查过两次以上（主查询 + 坏块/忙块查的是别的块）。
  CHECK_TRUE(node.query->Hotness(kFile) >= 3u);

  thread.Stop();
  thread.Join();
}

#endif  // UVPP_HAS_FILTER_CRYPTO

// ---------------------------------------------------------------------------
// 4. 订阅：副本被别的节点发布/改坏 → 推送 + 去重
// ---------------------------------------------------------------------------

struct Subscribed {
  std::shared_ptr<Client> publisher;
  std::shared_ptr<Client> subscriber;
  std::shared_ptr<CatalogClient> publisher_catalog;
  std::shared_ptr<QueryClient> subscriber_query;
  ClientId publisher_id;

  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Cell<unsigned> active{0};
  uvpp_test::Cell<unsigned> event_added{kPending};
  uvpp_test::Cell<unsigned> seq_added{0};
  uvpp_test::Cell<unsigned> event_corrupt{kPending};
  uvpp_test::Cell<unsigned> seq_corrupt{0};
  uvpp_test::Cell<unsigned> filter_first_new{0};
  uvpp_test::Cell<unsigned> filter_second_new{0};
  uvpp_test::Cell<unsigned> filter_dup{0};
  uvpp_test::Cell<unsigned> owner_ok{0};
};

constexpr std::uint32_t kSubBlock = 21;

Task<void> SubscribeFlow(Subscribed* t) {
  auto hello_p = co_await t->publisher->Connect();
  if (!hello_p) {
    t->status = hello_p.error();
    co_return;
  }
  t->publisher_id = t->publisher->client_id();
  auto hello_s = co_await t->subscriber->Connect();
  if (!hello_s) {
    t->status = hello_s.error();
    co_return;
  }

  // 先订阅一个**还不存在**的块：订阅不该要求资源已经存在（那正是它存在的理由）。
  auto ok = co_await t->subscriber_query->Subscribe(kFile, kSubBlock, 300);
  if (!ok) {
    t->status = ok.error();
    co_return;
  }
  t->active = ok->active;

  NotifyFilter filter;

  // 发布者上线这一块 → 订阅者应当收到 `kAdded`。
  t->publisher_catalog->Set(ReplicaOf(kSubBlock, uvpp::signaling::quality_bits::kLan,
                                      ReplicaState::kAvailable, 600));
  auto flushed = co_await t->publisher_catalog->FlushAll();
  if (!flushed) {
    t->status = flushed.error();
    co_return;
  }

  uvpp::Deadline deadline(uvpp::Loop::Current(), 10s);
  auto first = co_await t->subscriber->Receive(deadline.Token());
  if (!first) {
    t->status = first.error();
    co_return;
  }
  auto parsed = uvpp::signaling::ParseMessage(*first);
  if (!parsed) {
    t->status = parsed.error();
    co_return;
  }
  auto* notify = std::get_if<Notify>(&*parsed);
  if (notify == nullptr) {
    t->status = -2;
    co_return;
  }
  t->event_added = static_cast<unsigned>(notify->event);
  t->seq_added = notify->seq;
  t->owner_ok = notify->owner == t->publisher_id ? 1u : 0u;
  t->filter_first_new = filter.Accept(*notify) ? 1u : 0u;

  // 同一块改成坏块 → `kCorrupt`，序号递增。
  t->publisher_catalog->Touch(kFile, kSubBlock, 600, ReplicaState::kCorrupt);
  auto touched = co_await t->publisher_catalog->FlushAll();
  if (!touched) {
    t->status = touched.error();
    co_return;
  }

  uvpp::Deadline deadline2(uvpp::Loop::Current(), 10s);
  auto second = co_await t->subscriber->Receive(deadline2.Token());
  if (!second) {
    t->status = second.error();
    co_return;
  }
  auto parsed2 = uvpp::signaling::ParseMessage(*second);
  if (!parsed2) {
    t->status = parsed2.error();
    co_return;
  }
  auto* notify2 = std::get_if<Notify>(&*parsed2);
  if (notify2 == nullptr) {
    t->status = -3;
    co_return;
  }
  t->event_corrupt = static_cast<unsigned>(notify2->event);
  t->seq_corrupt = notify2->seq;
  // 一条新的应该被收下，同一条再来一次必须被丢（断线重连补发是常态）。
  t->filter_second_new = filter.Accept(*notify2) ? 1u : 0u;
  t->filter_dup = filter.Accept(*notify2) ? 0u : 1u;

  t->status = 0;
  co_await t->publisher->Close();
  co_await t->subscriber->Close();
}

UVPP_TEST(query, subscription_pushes_catalog_changes) {
  LoopThread thread("query-subscribe");
  thread.Start();
  Node node;
  CHECK_TRUE(StartNode(thread, &node, nullptr));

  Subscribed state;
  state.publisher = MakeClient(thread, node.port, "pub");
  state.subscriber = MakeClient(thread, node.port, "sub");
  CHECK_TRUE(state.publisher && state.subscriber);
  thread.RunInLoopSync([&]() {
    state.publisher_catalog = *CatalogClient::Create(state.publisher);
    state.subscriber_query = *QueryClient::Create(state.subscriber);
  });

  Spawn(thread, SubscribeFlow(&state));
  CHECK_TRUE(uvpp_test::WaitFor([&] { return state.status.get() != kPending; }, 30s));

  CHECK_EQ(state.status.get(), 0);
  CHECK_EQ(state.active.get(), 1u);
  CHECK_EQ(state.event_added.get(), static_cast<unsigned>(NotifyEvent::kAdded));
  CHECK_EQ(state.seq_added.get(), 1u);
  CHECK_EQ(state.owner_ok.get(), 1u);
  CHECK_EQ(state.event_corrupt.get(), static_cast<unsigned>(NotifyEvent::kCorrupt));
  CHECK_EQ(state.seq_corrupt.get(), 2u);
  CHECK_EQ(state.filter_first_new.get(), 1u);
  CHECK_EQ(state.filter_second_new.get(), 1u);
  CHECK_EQ(state.filter_dup.get(), 1u);
  CHECK_EQ(node.query->subscriber_count(), 1u);
  CHECK_TRUE(node.query->stats().notifies >= 2u);

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 5. 订阅租期：不续 = 不要了（过期后不再推送，且自动从表里清掉）
// ---------------------------------------------------------------------------

UVPP_TEST(query, expired_subscriptions_stop_receiving) {
  LoopThread thread("query-sub-expiry");
  thread.Start();
  Node node;
  CHECK_TRUE(StartNode(thread, &node, nullptr));

  uvpp_test::Cell<int> status{kPending};
  uvpp_test::Cell<unsigned> active{0};
  struct State {
    std::shared_ptr<QueryService> query;
    uvpp_test::Cell<int>* status;
    uvpp_test::Cell<unsigned>* active;
  } state{node.query, &status, &active};

  auto client = MakeClient(thread, node.port, "sub2");
  CHECK_TRUE(client != nullptr);
  std::shared_ptr<QueryClient> query_client;
  thread.RunInLoopSync([&]() { query_client = *QueryClient::Create(client); });

  thread.RunInLoopSync([&]() {
    UVPP_GO(thread.loop(), [](State* s, std::shared_ptr<Client> c,
                              std::shared_ptr<QueryClient> qc) -> Task<void> {
      auto hello = co_await c->Connect();
      if (!hello) {
        *s->status = hello.error();
        co_return;
      }
      // 1 秒租期：短到测试等得起，又长到握手不会先把订阅挤掉。
      auto ok = co_await qc->Subscribe(kFile, 31, 1);
      if (!ok) {
        *s->status = ok.error();
        co_return;
      }
      *s->active = ok->active;
      co_await uvpp::SleepFor(1500ms);
      // 服务端的惰性清理：查询/推送时清，也可以显式扫。
      s->query->SweepSubscriptions(0);
      *s->status = 0;
      co_await c->Close();
    }(&state, client, query_client));
  });

  CHECK_TRUE(uvpp_test::WaitFor([&] { return status.get() != kPending; }, 15s));
  CHECK_EQ(status.get(), 0);
  CHECK_EQ(active.get(), 1u);
  CHECK_EQ(node.query->subscriber_count(), 0u);  // 到期即退订，不需要客户端说

  thread.Stop();
  thread.Join();
}

}  // namespace
