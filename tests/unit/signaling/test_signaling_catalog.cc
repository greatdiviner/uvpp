// Tests for the signaling catalog: the three catalog messages on the wire, the
// server state machine (replay window, duplicate batches, epoch, leases, rate
// limiting, all-or-nothing batches) and CatalogClient end to end.
//
// SPDX-License-Identifier: MIT

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <uvpp/core/clock.h>
#include <uvpp/uvpp.h>

#include "test_framework.h"
#include "test_support.h"

using namespace std::chrono_literals;

namespace {

using uvpp::Endpoint;
using uvpp::IsError;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::signaling::CatalogChange;
using uvpp::signaling::CatalogClient;
using uvpp::signaling::CatalogClientOptions;
using uvpp::signaling::CatalogClientStats;
using uvpp::signaling::CatalogDelta;
using uvpp::signaling::CatalogOp;
using uvpp::signaling::CatalogOptions;
using uvpp::signaling::CatalogService;
using uvpp::signaling::CatalogSnapshot;
using uvpp::signaling::CatalogStatus;
using uvpp::signaling::CatalogStore;
using uvpp::signaling::Client;
using uvpp::signaling::ClientId;
using uvpp::signaling::ClientOptions;
using uvpp::signaling::Envelope;
using uvpp::signaling::ErrorReply;
using uvpp::signaling::HelloOk;
using uvpp::signaling::MemoryCatalogStore;
using uvpp::signaling::Message;
using uvpp::signaling::Replica;
using uvpp::signaling::ReplicaRecord;
using uvpp::signaling::ReplicaState;
using uvpp::signaling::Server;
using uvpp::signaling::ServerOptions;
using uvpp::signaling::Status;
using uvpp::signaling::UserId;

/// 接受 `good:<user>`：目录用例关心的是"有身份"，签名本身在 signaling 用例里覆盖。
class TestAuth final : public uvpp::signaling::AuthVerifier {
 public:
  Task<Result<UserId>> Verify(std::string_view token, const ClientId* claimed) override {
    (void)claimed;
    if (token.rfind("good:", 0) != 0) {
      co_return uvpp::Error(UV_EACCES);
    }
    co_return UserId{std::string(token.substr(5))};
  }
};

Replica MakeReplica(std::string file_id, std::uint32_t block_id, std::uint64_t size,
                    std::uint32_t lease_s = 600) {
  Replica replica;
  replica.file_id = std::move(file_id);
  replica.block_id = block_id;
  replica.hash = "hash-" + std::to_string(block_id);
  replica.size = size;
  replica.lease_s = lease_s;
  return replica;
}

CatalogOp AddOp(Replica replica) {
  CatalogOp op;
  op.change = CatalogChange::kAdd;
  op.replica = std::move(replica);
  return op;
}

CatalogOp DelOp(std::string file_id, std::uint32_t block_id) {
  CatalogOp op;
  op.change = CatalogChange::kDel;
  op.replica.file_id = std::move(file_id);
  op.replica.block_id = block_id;
  return op;
}

CatalogDelta MakeDelta(std::uint32_t base_seq, std::uint32_t seq, std::vector<CatalogOp> ops) {
  CatalogDelta delta;
  delta.base_seq = base_seq;
  delta.seq = seq;
  delta.epoch = 1;
  delta.ops = std::move(ops);
  return delta;
}

/// 消息 → 帧 → 帧解析 → 强类型消息，走的是线上真实的那条路。
Result<Message> RoundTrip(const Message& message) {
  std::string frame;
  uvpp::signaling::EncodeFrame(uvpp::signaling::MakeEnvelope(message), &frame);
  Envelope envelope;
  auto decoded = DecodeFrame(frame, &envelope);
  if (!decoded) {
    return uvpp::Error(decoded.error());
  }
  return uvpp::signaling::ParseMessage(envelope);
}

const Status* ReplyStatus(const Message& message) {
  if (auto* error = std::get_if<ErrorReply>(&message)) {
    return &error->status;
  }
  return nullptr;
}

const CatalogStatus* ReplyBody(const Message& message) { return std::get_if<CatalogStatus>(&message); }

// ---------------------------------------------------------------------------
// 服务端节点
// ---------------------------------------------------------------------------

struct Node {
  std::shared_ptr<MemoryCatalogStore> store = std::make_shared<MemoryCatalogStore>();
  std::shared_ptr<CatalogService> service;
  std::shared_ptr<Server> server;
  unsigned short port = 0;
};

/// 起一个只挂了 catalog service 的信令节点。
///
/// `drop_on_close` 把 `on_session_closed` 接到 `DropOwner`：客户端进程崩掉时它声明的
/// 副本必须跟着消失，否则得等租期到期（最长 `max_lease_s`）。
bool StartNode(LoopThread& thread, Node* node, CatalogOptions options, bool drop_on_close = true) {
  bool started = false;
  thread.RunInLoopSync([&]() {
    auto created = CatalogService::Create(node->store, options);
    if (!created) {
      return;
    }
    node->service = *created;

    ServerOptions server_options;
    server_options.bind = Endpoint::LoopbackIpv4(0);
    server_options.node = "catalog-node";
    server_options.heartbeat = 200ms;
    server_options.idle_timeout = 10s;
    server_options.caps.block_bytes = 8u << 20;
    if (drop_on_close) {
      std::weak_ptr<CatalogService> service = node->service;
      Loop* loop = thread.loop();
      server_options.on_session_closed = [service, loop](const uvpp::signaling::ClosedSession& closed) {
        if (!closed.ready) {
          return;
        }
        if (auto strong = service.lock()) {
          UVPP_GO(loop, strong->DropOwner(closed.client));
        }
      };
    }

    uvpp::signaling::ServerDependencies deps;
    deps.ids = std::make_shared<uvpp::signaling::SnowflakeIds>(11);
    deps.auth = std::make_shared<TestAuth>();
    deps.service = node->service;
    auto server = Server::Create(thread.loop(), server_options, deps);
    if (!server) {
      return;
    }
    node->server = *server;
    node->port = node->server->local_endpoint().port();
    UVPP_GO(thread.loop(), node->server->Serve());
    started = true;
  });
  return started;
}

struct Conn {
  uvpp_test::Cell<int> status{-1};
  HelloOk hello;
  std::shared_ptr<Client> client;
};

Task<void> ConnectScenario(std::shared_ptr<Client> client, Conn* conn) {
  auto hello = co_await client->Connect();
  if (!hello) {
    conn->status = hello.error();
    co_return;
  }
  conn->hello = *hello;
  conn->status = 0;
}

void Dial(LoopThread& thread, unsigned short port, Conn* conn) {
  thread.RunInLoopSync([&]() {
    ClientOptions options;
    options.server = Endpoint::LoopbackIpv4(port);
    options.token = "good:alice";
    options.device_hint = "dev-catalog";
    auto created = Client::Create(thread.loop(), options);
    if (!created) {
      conn->status = created.error();
      return;
    }
    conn->client = *created;
    UVPP_GO(thread.loop(), ConnectScenario(conn->client, conn));
  });
}

Task<void> CloseScenario(std::shared_ptr<Client> client, uvpp_test::Cell<int>* done) {
  co_await client->Close();
  *done = 0;
}

void CloseClient(LoopThread& thread, const std::shared_ptr<Client>& client) {
  if (!client) {
    return;
  }
  uvpp_test::Cell<int> done{-1};
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), CloseScenario(client, &done)); });
  uvpp_test::WaitFor([&]() { return done.get() != -1; }, 5s);
}

/// 在 loop 线程上起一个场景；场景的返回值全部写进 `out` 指针（帧里只放值/指针）。
template <class Factory>
void Run(LoopThread& thread, Factory factory) {
  thread.RunInLoopSync([&]() { UVPP_GO(thread.loop(), factory()); });
}

// ---------------------------------------------------------------------------
// 场景（自由函数）
// ---------------------------------------------------------------------------

struct Rows {
  int status = -1;
  std::size_t total = 0;
  std::size_t owned = 0;
  std::vector<ReplicaRecord> found;
  std::size_t swept = 0;
};

Task<void> InspectScenario(CatalogService* service, ClientId owner, std::string file_id,
                           std::uint32_t block_id, Rows* out) {
  auto store = service->store();
  auto total = co_await store->Count();
  if (!total) {
    out->status = total.error();
    co_return;
  }
  out->total = *total;
  auto owned = co_await store->CountOwner(owner);
  if (!owned) {
    out->status = owned.error();
    co_return;
  }
  out->owned = *owned;
  auto found = co_await store->Lookup(file_id, block_id);
  if (!found) {
    out->status = found.error();
    co_return;
  }
  out->found = *found;
  out->status = 0;
}

void Inspect(LoopThread& thread, CatalogService* service, ClientId owner, const std::string& file_id,
             std::uint32_t block_id, Rows* out) {
  Run(thread, [&] { return InspectScenario(service, owner, file_id, block_id, out); });
  uvpp_test::WaitFor([&] { return out->status != -1; }, 10s);
}

Task<void> SweepScenario(CatalogService* service, Rows* out) {
  auto swept = co_await service->Sweep();
  if (!swept) {
    out->status = swept.error();
    co_return;
  }
  out->swept = *swept;
  auto total = co_await service->store()->Count();
  if (!total) {
    out->status = total.error();
    co_return;
  }
  out->total = *total;
  out->status = 0;
}

Task<void> SeedScenario(std::shared_ptr<MemoryCatalogStore> store, Rows* out) {
  ReplicaRecord expiring;
  expiring.owner = ClientId::FromUint64(1);
  expiring.replica = MakeReplica("/a", 0, 10);
  expiring.expires_ms = 2000;
  ReplicaRecord forever;
  forever.owner = ClientId::FromUint64(1);
  forever.replica = MakeReplica("/b", 0, 10);
  forever.expires_ms = 0;
  auto first = co_await store->Upsert(expiring);
  if (!first) {
    out->status = first.error();
    co_return;
  }
  auto second = co_await store->Upsert(forever);
  if (!second) {
    out->status = second.error();
    co_return;
  }
  auto total = co_await store->Count();
  if (!total) {
    out->status = total.error();
    co_return;
  }
  out->total = *total;
  out->status = 0;
}

Task<void> LookupScenario(std::shared_ptr<MemoryCatalogStore> store, Rows* out) {
  auto found = co_await store->Lookup("/a", 0);
  if (!found) {
    out->status = found.error();
    co_return;
  }
  auto total = co_await store->Count();
  if (!total) {
    out->status = total.error();
    co_return;
  }
  out->found = *found;
  out->total = *total;
  out->status = 0;
}

Task<void> SweepStoreScenario(std::shared_ptr<MemoryCatalogStore> store, std::uint64_t now_ms, Rows* out) {
  auto swept = co_await store->EraseExpired(now_ms);
  if (!swept) {
    out->status = swept.error();
    co_return;
  }
  out->swept = swept->size();
  auto total = co_await store->Count();
  if (!total) {
    out->status = total.error();
    co_return;
  }
  out->total = *total;
  out->status = 0;
}

struct Flush {
  int status = -1;
  Status reply_status = Status::kOk;
  std::uint32_t applied_seq = 0;
  std::size_t pending = 0;
  std::uint32_t sync_seq = 0;
  CatalogClientStats stats;
};

Task<void> FlushScenario(std::shared_ptr<CatalogClient> index, std::size_t max_batches, Flush* out) {
  auto reply = co_await index->FlushAll({}, max_batches);
  if (!reply) {
    out->status = reply.error();
    co_return;
  }
  out->reply_status = reply->status;
  out->applied_seq = reply->applied_seq();
  out->pending = index->pending();
  out->sync_seq = index->sync_seq();
  out->stats = index->stats();
  out->status = 0;
}

struct Reply {
  int status = -1;
  Message message;
};

Task<void> RequestScenario(std::shared_ptr<Client> client, Message message, Reply* out) {
  auto reply = co_await client->Request(message, uvpp::CancelToken{});
  if (!reply) {
    out->status = reply.error();
    co_return;
  }
  out->message = *reply;
  out->status = 0;
}

// ---------------------------------------------------------------------------
// 编解码
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_catalog, catalog_messages_round_trip) {
  CatalogDelta delta = MakeDelta(7, 8, {AddOp(MakeReplica("/movie/a.mp4", 3, 4096, 120))});
  delta.ops.push_back(DelOp("/movie/a.mp4", 4));

  auto parsed = RoundTrip(Message{delta});
  CHECK_TRUE(parsed.has_value());
  if (!parsed) {
    return;
  }
  auto* decoded = std::get_if<CatalogDelta>(&*parsed);
  CHECK_TRUE(decoded != nullptr);
  if (decoded == nullptr) {
    return;
  }
  CHECK_EQ(decoded->base_seq, 7u);
  CHECK_EQ(decoded->seq, 8u);
  CHECK_EQ(decoded->epoch, 1u);
  CHECK_EQ(decoded->ops.size(), 2u);
  if (decoded->ops.size() == 2) {
    CHECK_TRUE(decoded->ops[0].change == CatalogChange::kAdd);
    CHECK_EQ(decoded->ops[0].replica.file_id, std::string("/movie/a.mp4"));
    CHECK_EQ(decoded->ops[0].replica.block_id, 3u);
    CHECK_EQ(decoded->ops[0].replica.size, 4096u);
    CHECK_EQ(decoded->ops[0].replica.lease_s, 120u);
    CHECK_EQ(decoded->ops[0].replica.hash, std::string("hash-3"));
    // kDel 只带 file_id + block_id，其余字段是默认值。
    CHECK_TRUE(decoded->ops[1].change == CatalogChange::kDel);
    CHECK_EQ(decoded->ops[1].replica.block_id, 4u);
    CHECK_EQ(decoded->ops[1].replica.size, 0u);
  }

  CatalogSnapshot snapshot;
  snapshot.epoch = 2;
  Replica broken = MakeReplica("/movie/b.mp4", 0, 100);
  broken.state = ReplicaState::kCorrupt;
  broken.quality = 0x11;
  snapshot.entries = {MakeReplica("/movie/b.mp4", 0, 100), broken};
  auto snapshot_parsed = RoundTrip(Message{snapshot});
  CHECK_TRUE(snapshot_parsed.has_value());
  if (snapshot_parsed) {
    auto* snapshot_decoded = std::get_if<CatalogSnapshot>(&*snapshot_parsed);
    CHECK_TRUE(snapshot_decoded != nullptr);
    if (snapshot_decoded != nullptr) {
      CHECK_EQ(snapshot_decoded->epoch, 2u);
      CHECK_EQ(snapshot_decoded->entries.size(), 2u);
      if (snapshot_decoded->entries.size() == 2) {
        CHECK_TRUE(snapshot_decoded->entries[1].state == ReplicaState::kCorrupt);
        CHECK_EQ(snapshot_decoded->entries[1].quality, 0x11u);
      }
    }
  }

  CatalogStatus status;
  status.applied_seq = 9;
  status.epoch = 1;
  status.entries = {MakeReplica("/movie/a.mp4", 3, 4096, 30)};
  status.entries[0].state = ReplicaState::kBusy;
  auto status_parsed = RoundTrip(Message{status});
  CHECK_TRUE(status_parsed.has_value());
  if (status_parsed) {
    auto* status_decoded = std::get_if<CatalogStatus>(&*status_parsed);
    CHECK_TRUE(status_decoded != nullptr);
    if (status_decoded != nullptr) {
      CHECK_EQ(status_decoded->applied_seq, 9u);
      CHECK_EQ(status_decoded->entries.size(), 1u);
      if (!status_decoded->entries.empty()) {
        CHECK_TRUE(status_decoded->entries[0].state == ReplicaState::kBusy);
      }
    }
  }
}

// ---------------------------------------------------------------------------
// 副本表
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_catalog, memory_store_hides_expired_rows_lazily) {
  LoopThread thread("uvpp.catalog.store");
  CHECK_EQ(thread.Start(), 0);

  auto store = std::make_shared<MemoryCatalogStore>();
  auto clock = std::make_shared<std::uint64_t>(1000);
  store->SetClock([clock] { return *clock; });

  Rows seeded;
  Run(thread, [&] { return SeedScenario(store, &seeded); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return seeded.status != -1; }, 5s));
  CHECK_EQ(seeded.status, 0);
  CHECK_EQ(seeded.total, 2u);

  // 到期之后 `Lookup` 必须自己过滤（惰性过期）：清扫可以停，死副本不能派给客户端。
  *clock = 2500;
  Rows expired;
  Run(thread, [&] { return LookupScenario(store, &expired); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return expired.status != -1; }, 5s));
  CHECK_EQ(expired.status, 0);
  CHECK_EQ(expired.found.size(), 0u);
  CHECK_EQ(expired.total, 2u);  // 还占着内存，等显式回收

  Rows swept;
  Run(thread, [&] { return SweepStoreScenario(store, 2500, &swept); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return swept.status != -1; }, 5s));
  CHECK_EQ(swept.status, 0);
  CHECK_EQ(swept.swept, 1u);
  CHECK_EQ(swept.total, 1u);

  Rows kept;
  Run(thread, [&] { return LookupScenario(store, &kept); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return kept.status != -1; }, 5s));
  CHECK_EQ(kept.total, 1u);  // `expires_ms == 0` 的那条永不过期

  thread.Stop();
  thread.Join();
}

// ---------------------------------------------------------------------------
// 端到端
// ---------------------------------------------------------------------------

UVPP_TEST(signaling_catalog, delta_applies_and_advances_the_sync_point) {
  LoopThread thread("uvpp.catalog.delta");
  CHECK_EQ(thread.Start(), 0);
  Node node;
  CHECK_TRUE(StartNode(thread, &node, CatalogOptions{}));
  Conn conn;
  Dial(thread, node.port, &conn);
  CHECK_TRUE(uvpp_test::WaitFor([&] { return conn.status.get() != -1; }, 10s));
  CHECK_EQ(conn.status.get(), 0);

  auto created = CatalogClient::Create(conn.client, CatalogClientOptions{});
  CHECK_TRUE(created.has_value());
  if (!created) {
    return;
  }
  auto index = *created;
  CHECK_TRUE(index->Set(MakeReplica("/movie/a.mp4", 0, 8u << 20)).has_value());
  CHECK_TRUE(index->Set(MakeReplica("/movie/a.mp4", 1, 4u << 20)).has_value());
  CHECK_EQ(index->pending(), 2u);

  Flush flush;
  Run(thread, [&] { return FlushScenario(index, 32, &flush); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return flush.status != -1; }, 10s));
  CHECK_EQ(flush.status, 0);
  CHECK_TRUE(flush.reply_status == Status::kOk);
  CHECK_EQ(flush.applied_seq, 1u);
  CHECK_EQ(flush.sync_seq, 1u);
  CHECK_EQ(flush.pending, 0u);
  CHECK_EQ(flush.stats.deltas_sent, 1u);
  CHECK_EQ(flush.stats.ops_sent, 2u);

  auto stats = node.service->stats();
  CHECK_EQ(stats.deltas, 1u);
  CHECK_EQ(stats.ops, 2u);

  Rows rows;
  Inspect(thread, node.service.get(), conn.hello.client_id, "/movie/a.mp4", 1, &rows);
  CHECK_EQ(rows.status, 0);
  CHECK_EQ(rows.total, 2u);
  CHECK_EQ(rows.owned, 2u);
  CHECK_EQ(rows.found.size(), 1u);
  if (!rows.found.empty()) {
    CHECK_EQ(rows.found[0].replica.size, 4u << 20);
    CHECK_EQ(rows.found[0].replica.lease_s, 600u);
    CHECK_TRUE(rows.found[0].expires_ms != 0);
  }

  CloseClient(thread, conn.client);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling_catalog, replayed_batch_is_not_applied_twice) {
  LoopThread thread("uvpp.catalog.replay");
  CHECK_EQ(thread.Start(), 0);
  Node node;
  CHECK_TRUE(StartNode(thread, &node, CatalogOptions{}));
  Conn conn;
  Dial(thread, node.port, &conn);
  CHECK_TRUE(uvpp_test::WaitFor([&] { return conn.status.get() != -1; }, 10s));
  CHECK_EQ(conn.status.get(), 0);

  Message batch{MakeDelta(0, 1, {AddOp(MakeReplica("/x", 0, 100))})};

  Reply first;
  Run(thread, [&] { return RequestScenario(conn.client, batch, &first); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return first.status != -1; }, 10s));
  CHECK_EQ(first.status, 0);
  if (auto* body = ReplyBody(first.message)) {
    CHECK_EQ(body->applied_seq, 1u);
  } else {
    CHECK_TRUE(false);
  }

  // 断线重发：同 seq、同内容 → 吞掉，副作用不再执行一次。
  Reply second;
  Run(thread, [&] { return RequestScenario(conn.client, batch, &second); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return second.status != -1; }, 10s));
  CHECK_EQ(second.status, 0);
  if (auto* body = ReplyBody(second.message)) {
    CHECK_EQ(body->applied_seq, 1u);
  } else {
    CHECK_TRUE(false);
  }
  CHECK_EQ(node.service->stats().duplicate_batches, 1u);
  CHECK_EQ(node.service->stats().deltas, 1u);

  Rows rows;
  Inspect(thread, node.service.get(), conn.hello.client_id, "/x", 0, &rows);
  CHECK_EQ(rows.total, 1u);

  CloseClient(thread, conn.client);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling_catalog, out_of_window_base_seq_asks_for_resync) {
  LoopThread thread("uvpp.catalog.resync");
  CHECK_EQ(thread.Start(), 0);
  Node node;
  CHECK_TRUE(StartNode(thread, &node, CatalogOptions{}));
  Conn conn;
  Dial(thread, node.port, &conn);
  CHECK_TRUE(uvpp_test::WaitFor([&] { return conn.status.get() != -1; }, 10s));

  Reply reply;
  Run(thread, [&] {
    return RequestScenario(conn.client, Message{MakeDelta(5, 6, {AddOp(MakeReplica("/y", 0, 10))})},
                           &reply);
  });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return reply.status != -1; }, 10s));
  CHECK_EQ(reply.status, 0);
  auto* status = ReplyStatus(reply.message);
  CHECK_TRUE(status != nullptr);
  if (status != nullptr) {
    CHECK_TRUE(*status == Status::kResyncRequired);
  }
  CHECK_EQ(node.service->stats().resyncs, 1u);
  CHECK_EQ(node.service->stats().deltas, 0u);

  // 位点对不上时一条都不许落库：半批写入比不写更糟。
  Rows rows;
  Inspect(thread, node.service.get(), conn.hello.client_id, "/y", 0, &rows);
  CHECK_EQ(rows.total, 0u);

  CloseClient(thread, conn.client);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling_catalog, client_resyncs_with_a_snapshot_when_the_position_is_lost) {
  LoopThread thread("uvpp.catalog.fullsync");
  CHECK_EQ(thread.Start(), 0);
  Node node;
  CHECK_TRUE(StartNode(thread, &node, CatalogOptions{}));
  Conn conn;
  Dial(thread, node.port, &conn);
  CHECK_TRUE(uvpp_test::WaitFor([&] { return conn.status.get() != -1; }, 10s));

  // 第一个实例推一条，把服务端位点推到 1。
  auto first = *CatalogClient::Create(conn.client, CatalogClientOptions{});
  CHECK_TRUE(first->Set(MakeReplica("/old", 0, 10)).has_value());
  Flush flushed;
  Run(thread, [&] { return FlushScenario(first, 32, &flushed); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return flushed.status != -1; }, 10s));
  CHECK_TRUE(flushed.reply_status == Status::kOk);
  CHECK_EQ(flushed.sync_seq, 1u);

  // 第二个实例的位点是 0（进程重启、位点没持久化），内容也不同 → 服务端必须要求全量，
  // 客户端自动改发 snapshot，而不是被误判成"重复批次"然后静默丢块。
  auto second = *CatalogClient::Create(conn.client, CatalogClientOptions{});
  CHECK_TRUE(second->Set(MakeReplica("/new/0", 0, 10)).has_value());
  CHECK_TRUE(second->Set(MakeReplica("/new/1", 0, 10)).has_value());
  CHECK_TRUE(second->Set(MakeReplica("/new/2", 0, 10)).has_value());
  Flush resynced;
  Run(thread, [&] { return FlushScenario(second, 32, &resynced); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return resynced.status != -1; }, 10s));
  CHECK_EQ(resynced.status, 0);
  CHECK_TRUE(resynced.reply_status == Status::kOk);
  CHECK_EQ(resynced.stats.resyncs, 1u);
  CHECK_EQ(resynced.stats.snapshots_sent, 1u);
  CHECK_EQ(resynced.pending, 0u);
  CHECK_EQ(resynced.sync_seq, 0u);
  CHECK_TRUE(node.service->stats().resyncs >= 1u);

  Rows rows;
  Inspect(thread, node.service.get(), conn.hello.client_id, "/new/1", 0, &rows);
  CHECK_EQ(rows.status, 0);
  CHECK_EQ(rows.owned, 3u);  // 旧条目被整批替换掉
  CHECK_EQ(rows.total, 3u);
  CHECK_EQ(rows.found.size(), 1u);

  CloseClient(thread, conn.client);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling_catalog, leases_expire_on_the_server_clock) {
  LoopThread thread("uvpp.catalog.lease");
  CHECK_EQ(thread.Start(), 0);

  auto clock = std::make_shared<std::uint64_t>(1000);
  CatalogOptions options;
  options.now_ms = [clock] { return *clock; };
  Node node;
  CHECK_TRUE(StartNode(thread, &node, options));
  Conn conn;
  Dial(thread, node.port, &conn);
  CHECK_TRUE(uvpp_test::WaitFor([&] { return conn.status.get() != -1; }, 10s));

  CatalogClientOptions client_options;
  client_options.lease_s = 10;
  auto index = *CatalogClient::Create(conn.client, client_options);
  CHECK_TRUE(index->Set(MakeReplica("/lease", 0, 10, 0)).has_value());  // 0 → 用客户端默认 10s
  Flush flush;
  Run(thread, [&] { return FlushScenario(index, 32, &flush); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return flush.status != -1; }, 10s));
  CHECK_TRUE(flush.reply_status == Status::kOk);

  Rows alive;
  Inspect(thread, node.service.get(), conn.hello.client_id, "/lease", 0, &alive);
  CHECK_EQ(alive.found.size(), 1u);
  if (!alive.found.empty()) {
    CHECK_EQ(alive.found[0].replica.lease_s, 10u);
    CHECK_EQ(alive.found[0].expires_ms, 11'000ull);  // 1000 + 10s，服务端时钟算的
  }

  *clock = 12'000;  // 越过租期
  Rows dead;
  Inspect(thread, node.service.get(), conn.hello.client_id, "/lease", 0, &dead);
  CHECK_EQ(dead.found.size(), 0u);
  CHECK_EQ(dead.total, 1u);

  Rows swept;
  Run(thread, [&] { return SweepScenario(node.service.get(), &swept); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return swept.status != -1; }, 10s));
  CHECK_EQ(swept.status, 0);
  CHECK_EQ(swept.swept, 1u);
  CHECK_EQ(swept.total, 0u);

  CloseClient(thread, conn.client);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling_catalog, touch_renews_the_lease_and_carries_the_state) {
  LoopThread thread("uvpp.catalog.touch");
  CHECK_EQ(thread.Start(), 0);

  auto clock = std::make_shared<std::uint64_t>(1000);
  CatalogOptions options;
  options.now_ms = [clock] { return *clock; };
  Node node;
  CHECK_TRUE(StartNode(thread, &node, options));
  Conn conn;
  Dial(thread, node.port, &conn);
  CHECK_TRUE(uvpp_test::WaitFor([&] { return conn.status.get() != -1; }, 10s));

  auto index = *CatalogClient::Create(conn.client, CatalogClientOptions{});
  CHECK_TRUE(index->Set(MakeReplica("/touch", 0, 10, 30)).has_value());
  Flush flush;
  Run(thread, [&] { return FlushScenario(index, 32, &flush); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return flush.status != -1; }, 10s));
  CHECK_TRUE(flush.reply_status == Status::kOk);

  *clock = 6000;
  CHECK_TRUE(index->Touch("/touch", 0, 20, ReplicaState::kCorrupt).has_value());
  CHECK_EQ(index->pending(), 1u);
  Flush touched;
  Run(thread, [&] { return FlushScenario(index, 32, &touched); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return touched.status != -1; }, 10s));
  CHECK_TRUE(touched.reply_status == Status::kOk);

  Rows rows;
  Inspect(thread, node.service.get(), conn.hello.client_id, "/touch", 0, &rows);
  CHECK_EQ(rows.found.size(), 1u);
  if (!rows.found.empty()) {
    CHECK_TRUE(rows.found[0].replica.state == ReplicaState::kCorrupt);
    CHECK_EQ(rows.found[0].replica.lease_s, 20u);
    CHECK_EQ(rows.found[0].expires_ms, 26'000ull);  // 6000 + 20s
  }
  CHECK_EQ(node.service->stats().statuses, 1u);   // 续租走 catalog_status，不占位点
  CHECK_EQ(node.service->stats().deltas, 1u);     // 只有最初那条 Set
  CHECK_EQ(touched.stats.statuses_sent, 1u);      // 累计：续租只发了一条 catalog_status
  CHECK_EQ(touched.stats.deltas_sent, 1u);        // 累计：只有最初那条 Set
  CHECK_EQ(touched.pending, 0u);

  // 本地没有的块，Touch 直接 ENOENT：续租一条不存在的声明没有意义。
  CHECK_TRUE(IsError(index->Touch("/touch", 9, 20, ReplicaState::kAvailable), UV_ENOENT));

  CloseClient(thread, conn.client);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling_catalog, oversized_block_rejects_the_whole_batch) {
  LoopThread thread("uvpp.catalog.atomic");
  CHECK_EQ(thread.Start(), 0);

  CatalogOptions options;
  options.block_bytes = 1u << 20;  // 1 MiB 一块
  Node node;
  CHECK_TRUE(StartNode(thread, &node, options));
  Conn conn;
  Dial(thread, node.port, &conn);
  CHECK_TRUE(uvpp_test::WaitFor([&] { return conn.status.get() != -1; }, 10s));

  auto index = *CatalogClient::Create(conn.client, CatalogClientOptions{});
  CHECK_TRUE(index->Set(MakeReplica("/ok", 0, 1u << 20)).has_value());
  CHECK_TRUE(index->Set(MakeReplica("/too/big", 0, 2u << 20)).has_value());
  Flush flush;
  Run(thread, [&] { return FlushScenario(index, 32, &flush); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return flush.status != -1; }, 10s));
  CHECK_EQ(flush.status, 0);
  CHECK_TRUE(flush.reply_status == Status::kUnsupported);
  CHECK_EQ(flush.pending, 2u);  // 待发批次原样留着，修好再发
  CHECK_EQ(flush.sync_seq, 0u);

  // 合法的那一条也不能落库：整批要么全应用，要么全拒。
  Rows rows;
  Inspect(thread, node.service.get(), conn.hello.client_id, "/ok", 0, &rows);
  CHECK_EQ(rows.total, 0u);
  CHECK_EQ(node.service->stats().rejected, 1u);

  CloseClient(thread, conn.client);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling_catalog, epoch_mismatch_forces_a_snapshot) {
  LoopThread thread("uvpp.catalog.epoch");
  CHECK_EQ(thread.Start(), 0);

  CatalogOptions options;
  options.epoch = 3;
  Node node;
  CHECK_TRUE(StartNode(thread, &node, options));
  Conn conn;
  Dial(thread, node.port, &conn);
  CHECK_TRUE(uvpp_test::WaitFor([&] { return conn.status.get() != -1; }, 10s));

  CatalogClientOptions client_options;
  client_options.epoch = 2;  // 旧块大小
  auto index = *CatalogClient::Create(conn.client, client_options);
  CHECK_TRUE(index->Set(MakeReplica("/epoch", 0, 10)).has_value());
  Flush flush;
  Run(thread, [&] { return FlushScenario(index, 32, &flush); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return flush.status != -1; }, 10s));
  CHECK_EQ(flush.status, 0);
  // 增量被拒 → 自动全量 → 全量也带着旧纪元 → 客户端只能升级块大小再重来。
  CHECK_TRUE(flush.reply_status == Status::kVersionUnsupported);
  CHECK_EQ(flush.stats.resyncs, 1u);
  CHECK_EQ(flush.pending, 1u);
  CHECK_TRUE(node.service->stats().resyncs >= 1u);

  CloseClient(thread, conn.client);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling_catalog, rate_limiter_stops_a_flood_without_losing_the_batch) {
  LoopThread thread("uvpp.catalog.quota");
  CHECK_EQ(thread.Start(), 0);

  CatalogOptions options;
  options.rate_per_second = 0.001;  // 令牌几乎不补
  options.rate_burst = 2;
  Node node;
  CHECK_TRUE(StartNode(thread, &node, options));
  Conn conn;
  Dial(thread, node.port, &conn);
  CHECK_TRUE(uvpp_test::WaitFor([&] { return conn.status.get() != -1; }, 10s));

  CatalogClientOptions client_options;
  client_options.max_ops = 1;  // 每批一条 → 一批一个令牌
  auto index = *CatalogClient::Create(conn.client, client_options);
  for (int i = 0; i < 4; ++i) {
    CHECK_TRUE(index->Set(MakeReplica("/flood" + std::to_string(i), 0, 10)).has_value());
  }
  Flush flush;
  Run(thread, [&] { return FlushScenario(index, 8, &flush); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return flush.status != -1; }, 15s));
  CHECK_EQ(flush.status, 0);
  CHECK_TRUE(flush.reply_status == Status::kQuotaExceeded);
  CHECK_EQ(flush.sync_seq, 2u);  // 刚好用完 burst 的前两批
  CHECK_EQ(flush.pending, 2u);   // 被限的那一批还在待发队列里
  CHECK_TRUE(node.service->stats().rate_limited >= 1u);

  Rows rows;
  Inspect(thread, node.service.get(), conn.hello.client_id, "/flood0", 0, &rows);
  CHECK_EQ(rows.owned, 2u);

  CloseClient(thread, conn.client);
  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling_catalog, closing_the_session_drops_the_owner_replicas) {
  LoopThread thread("uvpp.catalog.sessionclose");
  CHECK_EQ(thread.Start(), 0);
  Node node;
  CHECK_TRUE(StartNode(thread, &node, CatalogOptions{}));
  Conn conn;
  Dial(thread, node.port, &conn);
  CHECK_TRUE(uvpp_test::WaitFor([&] { return conn.status.get() != -1; }, 10s));
  CHECK_EQ(conn.status.get(), 0);

  auto index = *CatalogClient::Create(conn.client, CatalogClientOptions{});
  CHECK_TRUE(index->Set(MakeReplica("/crash/0", 0, 10)).has_value());
  CHECK_TRUE(index->Set(MakeReplica("/crash/1", 0, 10)).has_value());
  Flush flush;
  Run(thread, [&] { return FlushScenario(index, 32, &flush); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return flush.status != -1; }, 10s));
  CHECK_TRUE(flush.reply_status == Status::kOk);

  Rows before;
  Inspect(thread, node.service.get(), conn.hello.client_id, "/crash/0", 0, &before);
  CHECK_EQ(before.owned, 2u);

  // 客户端掉线：`on_session_closed` → `DropOwner`，不用等租期。
  CloseClient(thread, conn.client);
  CHECK_TRUE(uvpp_test::WaitFor(
      [&] {
        Rows rows;
        Inspect(thread, node.service.get(), conn.hello.client_id, "/crash/0", 0, &rows);
        return rows.total == 0u;
      },
      10s));

  thread.Stop();
  thread.Join();
}

UVPP_TEST(signaling_catalog, deleting_a_block_removes_only_that_row) {
  LoopThread thread("uvpp.catalog.erase");
  CHECK_EQ(thread.Start(), 0);
  Node node;
  CHECK_TRUE(StartNode(thread, &node, CatalogOptions{}));
  Conn conn;
  Dial(thread, node.port, &conn);
  CHECK_TRUE(uvpp_test::WaitFor([&] { return conn.status.get() != -1; }, 10s));

  auto index = *CatalogClient::Create(conn.client, CatalogClientOptions{});
  CHECK_TRUE(index->Set(MakeReplica("/movie", 0, 10)).has_value());
  CHECK_TRUE(index->Set(MakeReplica("/movie", 1, 10)).has_value());
  Flush flush;
  Run(thread, [&] { return FlushScenario(index, 32, &flush); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return flush.status != -1; }, 10s));
  CHECK_TRUE(flush.reply_status == Status::kOk);

  CHECK_TRUE(index->Erase("/movie", 0).has_value());
  CHECK_EQ(index->pending(), 1u);
  CHECK_TRUE(index->Find("/movie", 0) == nullptr);  // 本地立刻生效
  Flush erased;
  Run(thread, [&] { return FlushScenario(index, 32, &erased); });
  CHECK_TRUE(uvpp_test::WaitFor([&] { return erased.status != -1; }, 10s));
  CHECK_TRUE(erased.reply_status == Status::kOk);

  Rows gone;
  Inspect(thread, node.service.get(), conn.hello.client_id, "/movie", 0, &gone);
  CHECK_EQ(gone.total, 1u);
  CHECK_EQ(gone.found.size(), 0u);
  Rows kept;
  Inspect(thread, node.service.get(), conn.hello.client_id, "/movie", 1, &kept);
  CHECK_EQ(kept.found.size(), 1u);
  if (!kept.found.empty()) {
    CHECK_EQ(kept.found[0].replica.block_id, 1u);
  }

  CloseClient(thread, conn.client);
  thread.Stop();
  thread.Join();
}

}  // namespace
