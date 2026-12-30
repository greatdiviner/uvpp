// v5.105.0: signaling L6 Redis-backed push delivery (only when UVPP_REDIS=ON).
//
// Uses an in-process fake RedisCommandExecutor to verify command shapes and
// reply parsing without a live Redis:
//   1. RedisPushRouteResolver batches room/peer routes into one MGET and maps
//      nil entries to offline peers; Redis error -> UV_EIO;
//   2. RedisPushFallbackStore uses XADD ... MAXLEN <limit> * payload <bytes> +
//      PEXPIRE 900000, bounded XRANGE replay, XDEL removal, DEL clear;
//   3. PushCoordinator end-to-end with Redis route resolver + Redis Stream
//      fallback: disconnected node queues, reconnect drains with same push_id.

#include "test_framework.h"
#include "test_support.h"

#include <uvpp/core/error.h>
#include <uvpp/core/go.h>
#include <uvpp/core/loop_thread.h>
#include <uvpp/core/task.h>
#include <uvpp/uvpp.h>

#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(UVPP_HAS_REDIS) && UVPP_HAS_REDIS

namespace {

using namespace std::chrono_literals;

using uvpp::Error;
using uvpp::Loop;
using uvpp::LoopThread;
using uvpp::Result;
using uvpp::Task;
using uvpp::signaling::MemoryPushNodeTransport;
using uvpp::signaling::MemoryPushRoomMemberProvider;
using uvpp::signaling::PushAckLedger;
using uvpp::signaling::PushCoordinator;
using uvpp::signaling::PushDeliveryOptions;
using uvpp::signaling::PushFallbackEntry;
using uvpp::signaling::PushRequest;
using uvpp::signaling::PushResponse;
using uvpp::signaling::PushRoute;
using uvpp::signaling::PushTargetKind;
using uvpp::signaling::RedisCommandExecutor;
using uvpp::signaling::RedisPushFallbackStore;
using uvpp::signaling::RedisPushRouteResolver;
using uvpp::store::redis::Command;
using uvpp::store::redis::Reply;
using uvpp_test::Cell;

class LoopFixture {
 public:
  explicit LoopFixture(const char* name = "uvpp.test.push_delivery_redis") : thread_(name) {}
  int Start() { return thread_.Start(); }
  Loop* loop() const noexcept { return thread_.loop(); }
  void Stop() {
    thread_.Stop();
    thread_.Join();
  }

 private:
  LoopThread thread_;
};

std::uint64_t ParseU64(std::string_view text) {
  std::uint64_t value = 0;
  for (const char ch : text) {
    value = value * 10 + static_cast<std::uint64_t>(ch - '0');
  }
  return value;
}

class FakeRedisExecutor final : public RedisCommandExecutor {
 public:
  struct StreamEntry {
    std::string id;
    std::string payload;
  };

  std::map<std::string, std::string> strings;
  std::map<std::string, std::deque<StreamEntry>> streams;
  std::map<std::string, std::uint64_t> expire_at;
  std::vector<std::vector<std::string>> commands;
  std::uint64_t now_ms = 1'800'000'000'000ull;
  std::uint64_t next_stream_id = 1;
  int fail_next = 0;

  bool Expired(const std::string& key) const {
    const auto it = expire_at.find(key);
    return it != expire_at.end() && it->second <= now_ms;
  }

  void Purge(const std::string& key) {
    if (Expired(key)) {
      strings.erase(key);
      streams.erase(key);
      expire_at.erase(key);
    }
  }

  Reply Exec(const Command& cmd) {
    if (fail_next > 0) {
      --fail_next;
      return Reply::Error("ERR injected");
    }
    const std::string name(cmd.Arg(0));
    if (name == "MGET") {
      std::vector<Reply> items;
      for (std::size_t i = 1; i < cmd.argc(); ++i) {
        const std::string key(cmd.Arg(i));
        Purge(key);
        auto it = strings.find(key);
        if (it == strings.end()) {
          items.push_back(Reply::Nil());
        } else {
          items.push_back(Reply::Bulk(it->second));
        }
      }
      return Reply::Array(std::move(items));
    }
    if (cmd.argc() < 2) {
      return Reply::Error("ERR wrong number of arguments");
    }
    const std::string key(cmd.Arg(1));
    Purge(key);
    if (name == "XADD") {
      std::size_t index = 2;
      std::uint64_t maxlen = 0;
      if (index < cmd.argc() && cmd.Arg(index) == "MAXLEN") {
        if (index + 1 >= cmd.argc()) {
          return Reply::Error("ERR syntax error");
        }
        maxlen = ParseU64(cmd.Arg(index + 1));
        index += 2;
      }
      if (index >= cmd.argc() || cmd.Arg(index) != "*") {
        return Reply::Error("ERR syntax error");
      }
      ++index;
      if (index + 1 >= cmd.argc() || cmd.Arg(index) != "payload") {
        return Reply::Error("ERR missing payload");
      }
      StreamEntry entry;
      entry.id = std::to_string(next_stream_id++) + "-0";
      entry.payload = std::string(cmd.Arg(index + 1));
      auto& stream = streams[key];
      stream.push_back(std::move(entry));
      while (maxlen > 0 && stream.size() > maxlen) {
        stream.pop_front();
      }
      return Reply::Bulk(streams[key].back().id);
    }
    if (name == "PEXPIRE") {
      const bool exists = strings.count(key) != 0 || streams.count(key) != 0;
      if (!exists) {
        return Reply::Integer(0);
      }
      expire_at[key] = now_ms + ParseU64(cmd.Arg(2));
      return Reply::Integer(1);
    }
    if (name == "XRANGE") {
      auto it = streams.find(key);
      if (it == streams.end()) {
        return Reply::Array({});
      }
      std::size_t limit = it->second.size();
      if (cmd.argc() >= 5 && cmd.Arg(3) == "COUNT") {
        limit = static_cast<std::size_t>(ParseU64(cmd.Arg(4)));
      }
      std::vector<Reply> items;
      for (const auto& entry : it->second) {
        if (items.size() >= limit) {
          break;
        }
        items.push_back(Reply::Array(
            {Reply::Bulk(entry.id),
             Reply::Array({Reply::Bulk("payload"), Reply::Bulk(entry.payload)})}));
      }
      return Reply::Array(std::move(items));
    }
    if (name == "XDEL") {
      auto it = streams.find(key);
      if (it == streams.end()) {
        return Reply::Integer(0);
      }
      auto& entries = it->second;
      std::int64_t erased = 0;
      for (std::size_t i = 2; i < cmd.argc(); ++i) {
        const std::string id(cmd.Arg(i));
        for (auto pos = entries.begin(); pos != entries.end();) {
          if (pos->id == id) {
            pos = entries.erase(pos);
            ++erased;
          } else {
            ++pos;
          }
        }
      }
      return Reply::Integer(erased);
    }
    if (name == "DEL") {
      int erased = 0;
      for (std::size_t i = 1; i < cmd.argc(); ++i) {
        const std::string k(cmd.Arg(i));
        Purge(k);
        erased += static_cast<int>(strings.erase(k) + streams.erase(k));
        expire_at.erase(k);
      }
      return Reply::Integer(erased);
    }
    return Reply::Error("ERR unknown command");
  }

  Task<Result<Reply>> Execute(const Command& command) override {
    std::vector<std::string> args;
    args.reserve(command.argc());
    for (std::size_t i = 0; i < command.argc(); ++i) {
      args.emplace_back(command.Arg(i));
    }
    commands.push_back(std::move(args));
    co_return Exec(command);
  }
};

template <class T>
bool RunSync(LoopFixture& fixture, Task<Result<T>> task, Result<T>* out) {
  auto done = std::make_shared<Cell<bool>>(false);
  auto slot = std::make_shared<std::optional<Result<T>>>();
  UVPP_GO(fixture.loop(),
          [](std::shared_ptr<std::optional<Result<T>>> slot, Task<Result<T>> body,
             std::shared_ptr<Cell<bool>> done) -> Task<void> {
            slot->emplace(co_await std::move(body));
            *done = true;
            co_return;
          }(slot, std::move(task), done));
  if (!uvpp_test::WaitFor([&]() { return done->get(); }, 5000ms)) {
    return false;
  }
  *out = std::move(**slot);
  return true;
}

// ---------------------------------------------------------------------------
// 1. Redis route resolver
// ---------------------------------------------------------------------------

UVPP_TEST(push_delivery_redis, route_resolver_batches_mget_and_maps_nil_offline) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto fake = std::make_shared<FakeRedisExecutor>();
  fake->strings["sig:route:peer-a"] = "node-1";
  fake->strings["sig:route:peer-c"] = "node-2";

  CHECK_TRUE(RedisPushRouteResolver::Create(std::shared_ptr<RedisCommandExecutor>()) == nullptr);
  auto resolver = RedisPushRouteResolver::Create(fake);
  CHECK_TRUE(resolver != nullptr);

  Result<std::map<std::string, PushRoute>> result = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, resolver->ResolveBatch({"peer-a", "peer-b", "peer-c"}), &result));
  CHECK_TRUE(result);
  if (result) {
    CHECK_EQ(result.value().size(), std::size_t{2});
    CHECK_EQ(result.value()["peer-a"].node_id, std::string("node-1"));
    CHECK_EQ(result.value()["peer-c"].node_id, std::string("node-2"));
    CHECK_TRUE(result.value().find("peer-b") == result.value().end());
  }
  CHECK_EQ(fake->commands.size(), std::size_t{1});
  if (!fake->commands.empty()) {
    CHECK_EQ(fake->commands[0][0], std::string("MGET"));
    CHECK_EQ(fake->commands[0].size(), std::size_t{4});
    CHECK_EQ(fake->commands[0][1], std::string("sig:route:peer-a"));
    CHECK_EQ(fake->commands[0][2], std::string("sig:route:peer-b"));
    CHECK_EQ(fake->commands[0][3], std::string("sig:route:peer-c"));
  }

  // Redis error reply -> UV_EIO.
  fake->fail_next = 1;
  Result<std::map<std::string, PushRoute>> failed = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, resolver->ResolveBatch({"peer-a"}), &failed));
  CHECK_TRUE(!failed);
  if (!failed) {
    CHECK_EQ(failed.error(), static_cast<int>(UV_EIO));
  }
  fixture.Stop();
}

// ---------------------------------------------------------------------------
// 2. Redis Stream fallback store
// ---------------------------------------------------------------------------

uvpp::signaling::wire::PushDeliver MakeDeliver(std::string push_id, std::string peer) {
  uvpp::signaling::wire::PushDeliver deliver;
  deliver.push_id = std::move(push_id);
  deliver.tenant_id = "tenant-a";
  deliver.app_id = "app-a";
  deliver.target_peer_id = std::move(peer);
  deliver.seq = 9;
  deliver.tenant_packet = "packet";
  deliver.flags = uvpp::signaling::wire::kPushFlagAckRequired;
  return deliver;
}

UVPP_TEST(push_delivery_redis, fallback_stream_bounds_ttl_replays_and_removes) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto fake = std::make_shared<FakeRedisExecutor>();
  CHECK_TRUE(RedisPushFallbackStore::Create(std::shared_ptr<RedisCommandExecutor>()) == nullptr);
  auto store = RedisPushFallbackStore::Create(fake, {}, 2, 15min);
  CHECK_TRUE(store != nullptr);

  for (const char* id : {"rp1", "rp2", "rp3"}) {
    Result<void> appended = Error(UV_EIO);
    CHECK_TRUE(RunSync(fixture, store->Append("node-1", MakeDeliver(id, "peer-a")), &appended));
    CHECK_TRUE(appended);
  }
  const std::string stream_key = "sig:deliver:node-1";
  CHECK_EQ(fake->streams[stream_key].size(), std::size_t{2});
  if (!fake->streams[stream_key].empty()) {
    const auto& latest = fake->streams[stream_key].back();
    auto decoded = uvpp::signaling::wire::DecodePushDeliver(latest.payload);
    CHECK_TRUE(decoded);
    if (decoded) {
      CHECK_EQ(decoded->push_id, std::string("rp3"));
      CHECK_EQ(decoded->target_peer_id, std::string("peer-a"));
    }
  }
  // Verify XADD MAXLEN 2 + PEXPIRE 900000 command shape.
  bool saw_xadd = false;
  bool saw_pexpire = false;
  for (const auto& args : fake->commands) {
    if (args.size() >= 7 && args[0] == "XADD") {
      saw_xadd = true;
      CHECK_EQ(args[1], stream_key);
      CHECK_EQ(args[2], std::string("MAXLEN"));
      CHECK_EQ(args[3], std::string("2"));
      CHECK_EQ(args[4], std::string("*"));
      CHECK_EQ(args[5], std::string("payload"));
    }
    if (args.size() >= 3 && args[0] == "PEXPIRE") {
      saw_pexpire = true;
      CHECK_EQ(args[1], stream_key);
      CHECK_EQ(args[2], std::string("900000"));
    }
  }
  CHECK_TRUE(saw_xadd);
  CHECK_TRUE(saw_pexpire);

  Result<std::vector<PushFallbackEntry>> peeked = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, store->Peek("node-1", 10), &peeked));
  CHECK_TRUE(peeked);
  if (peeked) {
    CHECK_EQ(peeked.value().size(), std::size_t{2});
    if (peeked.value().size() == 2) {
      CHECK_EQ(peeked.value()[0].deliver.push_id, std::string("rp2"));
      CHECK_EQ(peeked.value()[1].deliver.push_id, std::string("rp3"));
      const std::string first_id = peeked.value()[0].entry_id;
      Result<void> removed = Error(UV_EIO);
      CHECK_TRUE(RunSync(fixture, store->Remove("node-1", {first_id}), &removed));
      CHECK_TRUE(removed);
    }
  }
  Result<std::vector<PushFallbackEntry>> after_remove = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, store->Peek("node-1", 10), &after_remove));
  CHECK_TRUE(after_remove);
  if (after_remove) {
    CHECK_EQ(after_remove.value().size(), std::size_t{1});
    if (!after_remove.value().empty()) {
      CHECK_EQ(after_remove.value()[0].deliver.push_id, std::string("rp3"));
    }
  }
  Result<void> cleared = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, store->Clear("node-1"), &cleared));
  CHECK_TRUE(cleared);
  Result<std::vector<PushFallbackEntry>> empty = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, store->Peek("node-1", 10), &empty));
  CHECK_TRUE(empty);
  if (empty) {
    CHECK_TRUE(empty.value().empty());
  }
  fixture.Stop();
}

// ---------------------------------------------------------------------------
// 3. Coordinator with Redis route resolver + Redis fallback
// ---------------------------------------------------------------------------

UVPP_TEST(push_delivery_redis, coordinator_queues_and_replays_through_redis_stream) {
  LoopFixture fixture;
  CHECK_EQ(fixture.Start(), 0);
  auto fake = std::make_shared<FakeRedisExecutor>();
  fake->strings["sig:route:peer-a"] = "node-1";
  fake->strings["sig:route:peer-b"] = "node-1";
  auto resolver = RedisPushRouteResolver::Create(fake);
  auto fallback = RedisPushFallbackStore::Create(fake, {}, 8, 15min);
  CHECK_TRUE(resolver != nullptr);
  CHECK_TRUE(fallback != nullptr);
  auto rooms = std::make_shared<MemoryPushRoomMemberProvider>();
  rooms->SetMembers("room-1", {"peer-a", "peer-b"});
  auto transport = std::make_shared<MemoryPushNodeTransport>();

  auto created = PushCoordinator::Create(PushDeliveryOptions{}, resolver, rooms, transport, fallback);
  CHECK_TRUE(created);
  auto coordinator = *created;

  PushRequest request;
  request.tenant_id = "tenant-a";
  request.app_id = "app-a";
  request.target = PushTargetKind::kRoom;
  request.target_id = "room-1";
  request.push_id = "redis-room-push";
  request.tenant_packet = "payload";
  request.seq = 3;
  Result<PushResponse> pushed = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, coordinator->Push(request, 1000), &pushed));
  CHECK_TRUE(pushed);
  if (pushed) {
    CHECK_EQ(pushed->resolved_peers, std::size_t{2});
    CHECK_EQ(pushed->online_targets, std::size_t{2});
    CHECK_EQ(pushed->fallback_queued, std::size_t{2});
    CHECK_TRUE(pushed->fallback_used);
  }
  CHECK_EQ(fake->streams["sig:deliver:node-1"].size(), std::size_t{2});
  CHECK_EQ(coordinator->ack_ledger().size(), std::size_t{0});
  std::size_t mget_count = 0;
  for (const auto& args : fake->commands) {
    if (!args.empty() && args[0] == "MGET") {
      ++mget_count;
    }
  }
  CHECK_EQ(mget_count, std::size_t{1});  // room target = one batched lookup

  transport->SetConnected("node-1", true);
  Result<uvpp::signaling::PushFlushResult> replayed = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, coordinator->ReplayFallback("node-1", 1100), &replayed));
  CHECK_TRUE(replayed);
  if (replayed) {
    CHECK_EQ(replayed->replayed, std::size_t{2});
    CHECK_EQ(replayed->batches_sent, std::size_t{1});
  }
  CHECK_EQ(transport->batches().size(), std::size_t{1});
  if (!transport->batches().empty()) {
    const auto& batch = transport->batches()[0];
    CHECK_EQ(batch.node_id, std::string("node-1"));
    CHECK_EQ(batch.deliveries.size(), std::size_t{2});
    for (const auto& deliver : batch.deliveries) {
      CHECK_EQ(deliver.push_id, std::string("redis-room-push"));
      CHECK_EQ(deliver.flags, static_cast<std::uint32_t>(uvpp::signaling::wire::kPushFlagAckRequired));
    }
  }
  CHECK_EQ(coordinator->ack_ledger().size(), std::size_t{2});

  Result<std::vector<PushFallbackEntry>> remaining = Error(UV_EIO);
  CHECK_TRUE(RunSync(fixture, fallback->Peek("node-1", 8), &remaining));
  CHECK_TRUE(remaining);
  if (remaining) {
    CHECK_TRUE(remaining.value().empty());
  }
  CHECK_TRUE(coordinator->HandleAck("peer-a", "redis-room-push"));
  CHECK_EQ(coordinator->ack_ledger().size(), std::size_t{1});
  CHECK_TRUE(coordinator->ack_ledger().Contains("peer-b", "redis-room-push"));
  fixture.Stop();
}

}  // namespace

#endif  // UVPP_HAS_REDIS
